#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives an interactive TUI turn with a Code Mode execute permission prompt,
# grouped Execute tree output, Ctrl+T expansion, and /status reporting Code Mode.

require "io/console"
require "pty"
require "timeout"

abort "usage: codemode-ui.rb APP MOCK_DIR" unless ARGV.length == 2

app, mock_dir = ARGV
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

def strip_ansi(str)
  str.gsub(/\x1b\[[0-9;?]*[ -\/]*[@-~]/, "")
end

PTY.spawn(app) do |reader, writer, pid|
  writer.winsize = [24, 90]
  output = +""
  mutex = Mutex.new
  drain = Thread.new do
    loop do
      chunk = reader.readpartial(4096)
      mutex.synchronize { output << chunk }
    end
  rescue EOFError, Errno::EIO
    nil
  end

  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") }
  end

  # Trigger the codemode-ui mock scenario.
  writer.write("run refactor\r")
  writer.flush

  # Permission modal should show the human-readable summarized ops, not raw JSON.
  Timeout.timeout(10) do
    sleep 0.02 until mutex.synchronize {
      plain = strip_ansi(output)
      plain.include?("Allow once") && plain.include?("3 ops: rm old.ts, edit app.ts, shell [make test]")
    }
  end

  # Enter accepts the first option ("Allow once").
  writer.write("\r")
  writer.flush

  done_file = File.join(mock_dir, "done.txt")
  Timeout.timeout(10) do
    sleep 0.02 until File.exist?(done_file)
  end

  # Wait for Execute tree and collapsed output summary to render.
  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize {
      plain = strip_ansi(output)
      plain.include?("Execute") && plain.include?("rm old.ts") && plain.include?("Output 3 lines")
    }
  end

  # Ctrl+T expands the detailed shell output.
  writer.write("\x14")
  writer.flush
  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { strip_ansi(output).include?("42 tests passed") }
  end

  # /status should report Code Mode: soft.
  writer.write("/status\r")
  writer.flush
  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { strip_ansi(output).include?("Code Mode: soft") }
  end

  sleep 0.05
  writer.write("\x11")
  writer.flush
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
