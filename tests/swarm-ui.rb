#!/usr/bin/env ruby
# frozen_string_literal: true

# Drives an interactive TUI session exercising /swarm activation, live Swarm
# strip rendering, Alt+1/Alt+9/Alt+0 view switching, direct worker messaging,
# /status reporting Swarm state, and /kill all cleanup.

require "io/console"
require "pty"
require "timeout"

abort "usage: swarm-ui.rb APP [slash|cli-prompt]" unless ARGV.length == 1 || ARGV.length == 2

app = ARGV[0]
mode = ARGV[1] || "slash"
ENV["TERM"] = "xterm-256color" if ENV["TERM"].to_s.empty?

def strip_ansi(str)
  str.gsub(/\x1b\[(\d*)C/) { " " * ($1.empty? ? 1 : $1.to_i) }
     .gsub(/\x1b\[[0-9;?]*[ -\/]*[@-~]/, "")
     .gsub(/\x1b[()][0-9A-Za-z]/, "")
     .gsub(/\x1b[=>]/, "")
end

spawn_cmd = mode == "cli-prompt" ? [app, "swarm", "start worker"] : [app]

PTY.spawn(*spawn_cmd) do |reader, writer, pid|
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

  if mode == "slash"
    # Activate Swarm dynamically and send initial goal to coordinator.
    writer.write("/swarm start worker\r")
    writer.flush
  end

  wait_for.call("coordinator reply") do |plain|
    plain.include?("Coordinator spawned alpha")
  end

  # Force a full redraw so cell-diff skips across tab updates never split labels.
  writer.write("\x0c")
  writer.flush
  wait_for.call("swarm strip after redraw") do |plain|
    plain.match?(/\[1\]\s*alpha/) && plain.match?(/\[9\]\s*board/)
  end

  # Alt+1 switches to worker 'alpha' pane and shows its live transcript.
  writer.write("\x1b1")
  writer.flush
  wait_for.call("worker alpha pane") do |plain|
    plain.match?(/Worker\s*alpha/) && plain.match?(/Alpha\s*worker\s*reporting\s*in/)
  end

  # Typing while viewing alpha posts to @alpha and wakes alpha for turn 2.
  writer.write("follow up for alpha\r")
  writer.flush
  wait_for.call("alpha follow-up reply") do |plain|
    plain.match?(/Alpha\s*follow-up\s*done/)
  end

  # Alt+9 switches to the shared swarm board view; Ctrl+L forces a full screen redraw for verification.
  writer.write("\x1b9")
  writer.flush
  wait_for.call("swarm board header") do |plain|
    plain.include?("board (") && plain.match?(/Broadcast\s*to\s*@all/)
  end
  writer.write("\x0c")
  writer.flush
  wait_for.call("swarm board messages") do |plain|
    plain.match?(/#2\s*alpha/) && plain.match?(/alpha\s*board\s*hello/)
  end

  # Alt+0 returns to coordinator view; /status reports active Swarm.
  writer.write("\x1b0")
  writer.flush
  sleep 0.05
  writer.write("/status\r")
  writer.flush
  wait_for.call("/status swarm line") do |plain|
    plain.match?(/Swarm:\s*active/)
  end

  # /kill all stops active workers cleanly.
  writer.write("/kill all\r")
  writer.flush
  wait_for.call("/kill all notice") do |plain|
    plain.match?(/Killed\s*1\s*worker\(s\)/)
  end

  sleep 0.05
  writer.write("\x11")
  writer.flush
  _, status = Timeout.timeout(5) { Process.wait2(pid) }
  drain.join
  exit(status.exitstatus || 1)
end
