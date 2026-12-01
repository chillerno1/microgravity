#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives an interactive TUI session exercising /swarm activation, live Swarm
# strip rendering, Alt+1/Alt+9/Alt+0 view switching, direct worker messaging,
# /status reporting Swarm state, and /kill all cleanup.

require "io/console"
require "pty"
require "timeout"

abort "usage: swarm-ui.rb APP" unless ARGV.length == 1

app = ARGV[0]
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

def strip_ansi(str)
  str.gsub(/\x1b\[(\d*)C/) { " " * ($1.empty? ? 1 : $1.to_i) }
     .gsub(/\x1b\[[0-9;?]*[ -\/]*[@-~]/, "")
end

PTY.spawn(app) do |reader, writer, pid|
  writer.winsize = [26, 100]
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

  wait_for = lambda do |label, timeout_s = 10, &pred|
    Timeout.timeout(timeout_s) do
      sleep 0.02 until mutex.synchronize { pred.call(strip_ansi(output)) }
    end
  rescue Timeout::Error
    plain = mutex.synchronize { strip_ansi(output) }
    abort "Timed out waiting for #{label}. Output tail:\n#{plain[-1200..]}"
  end

  Timeout.timeout(5) do
    sleep 0.02 until mutex.synchronize { output.include?("\x1b[?2004h") }
  end

  # Activate Swarm dynamically and send initial goal to coordinator.
  writer.write("/swarm start worker\r")
  writer.flush

  wait_for.call("coordinator reply and swarm strip") do |plain|
    plain.include?("Coordinator spawned alpha") && plain.include?("[1] alpha") && plain.include?("[9] board")
  end

  # Alt+1 switches to worker 'alpha' pane and shows its live transcript.
  writer.write("\x1b1")
  writer.flush
  wait_for.call("worker alpha pane") do |plain|
    plain.include?("Worker alpha") && plain.include?("Alpha worker reporting in")
  end

  # Typing while viewing alpha posts to @alpha and wakes alpha for turn 2.
  writer.write("follow up for alpha\r")
  writer.flush
  wait_for.call("alpha follow-up reply") do |plain|
    plain.include?("Alpha follow-up done")
  end

  # Alt+9 switches to the shared swarm board view; Ctrl+L forces a full screen redraw for verification.
  writer.write("\x1b9")
  writer.flush
  wait_for.call("swarm board header") do |plain|
    plain.include?("board (") && plain.include?("Broadcast to @all")
  end
  writer.write("\x0c")
  writer.flush
  wait_for.call("swarm board messages") do |plain|
    plain.include?("#2 alpha") && plain.match?(/alpha\s*board\s*hello/)
  end

  # Alt+0 returns to coordinator view; /status reports active Swarm.
  writer.write("\x1b0")
  writer.flush
  sleep 0.05
  writer.write("/status\r")
  writer.flush
  wait_for.call("/status swarm line") do |plain|
    plain.include?("Swarm: active")
  end

  # /kill all stops active workers cleanly.
  writer.write("/kill all\r")
  writer.flush
  wait_for.call("/kill all notice") do |plain|
    plain.include?("Killed 1 worker(s)")
  end

  sleep 0.05
  writer.write("\x11")
  writer.flush
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
