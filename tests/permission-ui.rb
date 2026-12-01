#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives an interactive ACP permission prompt inside the real termbox2 UI.
# Selects the second option ("Allow always") with Down + Enter and quits cleanly.

require "io/console"
require "pty"
require "timeout"

abort "usage: permission-ui.rb APP MOCK_DIR" unless ARGV.length == 2

app, mock_dir = ARGV
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

PTY.spawn(app) do |reader, writer, pid|
  writer.winsize = [24, 80]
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

  writer.write("run ls\r")
  writer.flush

  Timeout.timeout(10) do
    sleep 0.02 until mutex.synchronize { output.include?("Allow always") }
  end

  # Down arrow selects "Allow always", Enter confirms.
  writer.write("\x1b[B\r")
  writer.flush

  decision_file = File.join(mock_dir, "decision.txt")
  Timeout.timeout(10) do
    sleep 0.02 until File.exist?(decision_file)
  end

  done_file = File.join(mock_dir, "done.txt")
  Timeout.timeout(10) do
    sleep 0.02 until File.exist?(done_file)
  end

  sleep 0.1
  writer.write("\x11")
  writer.flush
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
