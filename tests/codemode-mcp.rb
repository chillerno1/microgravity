#!/usr/bin/env ruby
# frozen_string_literal: true

# Exercises the built-in `microgravity mcp-codemode` stdio MCP server directly.

require "fileutils"
require "json"
require "open3"
require "tmpdir"

abort "usage: codemode-mcp.rb APP SUITE" unless ARGV.length == 2
APP, SUITE = ARGV

def assert_true(cond, msg)
  raise "ASSERTION FAILED: #{msg}" unless cond
end

def with_mcp(cwd, extra_args = [])
  cmd = [APP, "mcp-codemode", "--cwd", cwd, *extra_args]
  Open3.popen2(*cmd) do |stdin, stdout, wait_thr|
    req_id = 0
    rpc = lambda do |method, params = {}|
      req_id += 1
      stdin.puts(JSON.generate({ jsonrpc: "2.0", id: req_id, method: method, params: params }))
      stdin.flush
      line = stdout.gets
      raise "EOF waiting for response to #{method}" if line.nil?
      JSON.parse(line)
    end
    notify = lambda do |method, params = {}|
      stdin.puts(JSON.generate({ jsonrpc: "2.0", method: method, params: params }))
      stdin.flush
    end
    yield(rpc, notify, stdin, stdout)
    stdin.close
    status = wait_thr.value
    assert_true(status.exitstatus == 0, "mcp-codemode exited #{status.exitstatus}")
  end
end

def call_execute(rpc, args)
  resp = rpc.call("tools/call", { name: "execute", arguments: args })
  assert_true(resp["error"].nil?, "unexpected RPC error: #{resp.inspect}")
  res = resp["result"]
  [res["isError"] == false, res.dig("content", 0, "text").to_s]
end

Dir.mktmpdir("microgravity-codemode-") do |tmp|
  ws = File.join(tmp, "ws")
  extra = File.join(tmp, "extra")
  outside = File.join(tmp, "outside.txt")
  FileUtils.mkdir_p(ws)
  FileUtils.mkdir_p(extra)
  File.write(outside, "top secret\n")

  case SUITE
  when "protocol"
    with_mcp(ws) do |rpc, notify, stdin, stdout|
      init = rpc.call("initialize", { protocolVersion: "2025-06-18", capabilities: {}, clientInfo: { name: "test", version: "1" } })
      assert_true(init.dig("result", "protocolVersion") == "2025-06-18", "protocolVersion echo failed: #{init.inspect}")
      assert_true(init.dig("result", "capabilities", "tools") == {}, "capabilities.tools missing")
      assert_true(init.dig("result", "serverInfo", "name") == "microgravity-codemode", "serverInfo name mismatch")

      notify.call("notifications/initialized")
      ping = rpc.call("ping", {})
      assert_true(ping["result"] == {}, "ping failed: #{ping.inspect}")

      list = rpc.call("tools/list", {})
      tools = list.dig("result", "tools")
      assert_true(tools.is_a?(Array) && tools.length == 1 && tools[0]["name"] == "execute", "tools/list unexpected: #{list.inspect}")
      props = tools[0].dig("inputSchema", "properties")
      %w[ops blobs atomic rollback_on_shell_fail timeout_ms].each do |k|
        assert_true(props.key?(k), "execute schema missing #{k}")
      end

      # Malformed JSON returns -32700.
      stdin.puts("{not json")
      stdin.flush
      err_parse = JSON.parse(stdout.gets)
      assert_true(err_parse.dig("error", "code") == -32700, "expected -32700, got #{err_parse.inspect}")

      # Unknown method returns -32601.
      err_method = rpc.call("unknown/method", {})
      assert_true(err_method.dig("error", "code") == -32601, "expected -32601, got #{err_method.inspect}")

      # Unknown tool returns -32602.
      err_tool = rpc.call("tools/call", { name: "nonexistent", arguments: {} })
      assert_true(err_tool.dig("error", "code") == -32602, "expected -32602, got #{err_tool.inspect}")
    end
    puts "protocol ok"

  when "refactor"
    File.write(File.join(ws, "old.txt"), "remove me\n")
    File.write(File.join(ws, "app.cpp"), "const char* msg = \"a\\nb\";\nint x = 1;\nint y = 2;\n")

    with_mcp(ws) do |rpc, _notify|
      ok, text = call_execute(rpc, {
        blobs: {
          old_msg: "const char* msg = \"a\\nb\";",
          new_msg: "const char* msg = \"hello\\n\\\"world\\\"\";",
          new_header: "#pragma once\nint answer() { return 42; }\n",
        },
        ops: [
          { op: "rm", path: "old.txt" },
          {
            op: "edit",
            path: "app.cpp",
            edits: [
              { old_blob: "old_msg", new_blob: "new_msg" },
              { old: "int y = 2;", new: "int y = 42;" },
            ],
          },
          { op: "write", path: "include/answer.h", content_blob: "new_header" },
          { op: "read", path: "include/answer.h", start_line: 1, end_line: 2 },
          { op: "shell", command: "test ! -e old.txt && grep -q '42' app.cpp && echo VERIFIED" },
        ],
      })
      assert_true(ok, "refactor batch failed:\n#{text}")
      assert_true(text.include?("✓ rm old.txt"), "missing rm trace:\n#{text}")
      assert_true(text.include?("✓ edit app.cpp (+2 -2)"), "missing edit trace:\n#{text}")
      assert_true(text.include?("✓ write include/answer.h (2 lines, created)"), "missing write trace:\n#{text}")
      assert_true(text.include?("✓ read include/answer.h (lines 1-2 of 2)"), "missing read trace:\n#{text}")
      assert_true(text.include?("VERIFIED"), "missing shell output:\n#{text}")
      assert_true(!File.exist?(File.join(ws, "old.txt")), "old.txt should be deleted")
      assert_true(File.read(File.join(ws, "app.cpp")).include?('const char* msg = "hello\n\"world\"";'), "app.cpp double-escaping bug")
      assert_true(File.read(File.join(ws, "include/answer.h")).include?("return 42"), "include/answer.h content mismatch")
    end
    puts "refactor ok"

  when "rollback-staged"
    File.write(File.join(ws, "keep.txt"), "original keep\n")
    File.write(File.join(ws, "untouched.txt"), "still here\n")

    with_mcp(ws) do |rpc, _notify|
      ok, text = call_execute(rpc, {
        ops: [
          { op: "rm", path: "untouched.txt" },
          { op: "write", path: "fresh_dir/new.txt", content: "should never hit disk\n" },
          { op: "edit", path: "keep.txt", old: "original keep", new: "changed keep" },
          { op: "edit", path: "keep.txt", old: "does not exist", new: "boom" },
        ],
      })
      assert_true(!ok, "expected failure on missing old text")
      assert_true(text.include?("staged change(s); disk untouched"), "expected staged rollback note:\n#{text}")
      assert_true(File.read(File.join(ws, "keep.txt")) == "original keep\n", "keep.txt was mutated!")
      assert_true(File.read(File.join(ws, "untouched.txt")) == "still here\n", "untouched.txt was deleted!")
      assert_true(!Dir.exist?(File.join(ws, "fresh_dir")), "fresh_dir should not exist on disk!")
    end
    puts "rollback-staged ok"

  when "rollback-committed"
    target = File.join(ws, "data.txt")
    File.write(target, "v1\n")
    File.chmod(0o750, target)

    with_mcp(ws) do |rpc, _notify|
      ok, text = call_execute(rpc, {
        ops: [
          { op: "write", path: "sub/temp.txt", content: "temp\n" },
          { op: "edit", path: "data.txt", old: "v1", new: "v2" },
          { op: "shell", command: "grep -q v2 data.txt" },
          { op: "edit", path: "data.txt", old: "never-matches", new: "v3" },
        ],
      })
      assert_true(!ok, "expected failure after shell")
      assert_true(text.include?("rolled back 2 committed change(s)"), "expected committed rollback note:\n#{text}")
      assert_true(File.read(target) == "v1\n", "data.txt not restored to v1!")
      assert_true((File.stat(target).mode & 0o777) == 0o750, "data.txt permissions not restored!")
      assert_true(!File.exist?(File.join(ws, "sub/temp.txt")), "sub/temp.txt not removed on rollback!")
      assert_true(!Dir.exist?(File.join(ws, "sub")), "newly created empty dir sub/ not cleaned up!")
    end
    puts "rollback-committed ok"

  when "shell-policy"
    File.write(File.join(ws, "a.txt"), "before\n")
    with_mcp(ws) do |rpc, _notify|
      # Default rollback_on_shell_fail=false keeps committed edits when shell fails.
      ok, text = call_execute(rpc, {
        ops: [
          { op: "edit", path: "a.txt", old: "before", new: "after1" },
          { op: "shell", command: "echo failing-test >&2; exit 2" },
        ],
      })
      assert_true(!ok, "shell failure should fail batch")
      assert_true(text.include?("kept 1 committed change(s) before failed shell"), "expected kept note:\n#{text}")
      assert_true(text.include?("failing-test"), "expected stderr in output:\n#{text}")
      assert_true(File.read(File.join(ws, "a.txt")) == "after1\n", "edits should stay on default shell failure")

      # rollback_on_shell_fail=true rolls back committed edits on shell failure.
      ok2, text2 = call_execute(rpc, {
        rollback_on_shell_fail: true,
        ops: [
          { op: "edit", path: "a.txt", old: "after1", new: "after2" },
          { op: "shell", command: "exit 3" },
        ],
      })
      assert_true(!ok2, "shell failure should fail batch")
      assert_true(text2.include?("rolled back 1 committed change(s)"), "expected rollback:\n#{text2}")
      assert_true(File.read(File.join(ws, "a.txt")) == "after1\n", "a.txt should roll back to after1")

      # allow_fail=true continues the batch.
      ok3, text3 = call_execute(rpc, {
        ops: [
          { op: "shell", command: "exit 7", allow_fail: true },
          { op: "edit", path: "a.txt", old: "after1", new: "after3" },
        ],
      })
      assert_true(ok3, "allow_fail batch should succeed:\n#{text3}")
      assert_true(text3.include?("exit 7, allowed"), "expected allowed tag:\n#{text3}")
      assert_true(File.read(File.join(ws, "a.txt")) == "after3\n", "edit after allow_fail did not commit")
    end
    puts "shell-policy ok"

  when "pipeline"
    FileUtils.mkdir_p(File.join(ws, "src/core"))
    FileUtils.mkdir_p(File.join(ws, ".git"))
    File.write(File.join(ws, "src/a.h"), "int oldFn();\n")
    File.write(File.join(ws, "src/core/b.cpp"), "int x = oldFn() + oldFn();\n")
    File.write(File.join(ws, "src/other.txt"), "oldFn in txt\n")
    File.write(File.join(ws, ".git/ignored.cpp"), "oldFn in git\n")

    with_mcp(ws) do |rpc, _notify|
      ok, text = call_execute(rpc, {
        ops: [
          { op: "glob", pattern: "src/**/*.{h,cpp}", as: "cpp_files", silent: true },
          { op: "grep", pattern: "oldFn\\(", files_from: "cpp_files", as: "hits", silent: true },
          { op: "edit", files_from: "hits", old: "oldFn", new: "newFn", replace_all: true },
          { op: "read", files_from: "hits" },
        ],
      })
      assert_true(ok, "pipeline failed:\n#{text}")
      assert_true(text.include?("✓ glob src/**/*.{h,cpp} (2 matches)"), "glob count mismatch:\n#{text}")
      assert_true(text.include?("2 matches in 2 files"), "grep count mismatch:\n#{text}")
      assert_true(text.include?("✓ edit src/a.h (+1 -1)"), "missing a.h edit:\n#{text}")
      assert_true(text.include?("✓ edit src/core/b.cpp (+1 -1)"), "missing b.cpp edit:\n#{text}")
      assert_true(File.read(File.join(ws, "src/a.h")) == "int newFn();\n", "src/a.h not updated")
      assert_true(File.read(File.join(ws, "src/core/b.cpp")) == "int x = newFn() + newFn();\n", "src/core/b.cpp not updated")
      assert_true(File.read(File.join(ws, "src/other.txt")) == "oldFn in txt\n", "src/other.txt should be untouched")
      assert_true(File.read(File.join(ws, ".git/ignored.cpp")) == "oldFn in git\n", ".git should be skipped")
    end
    puts "pipeline ok"

  when "security"
    File.write(File.join(extra, "allowed.txt"), "from extra\n")
    File.binwrite(File.join(ws, "bin.dat"), "abc\x00def")
    escape_link = File.join(ws, "escape_link.txt")
    File.symlink(outside, escape_link)

    with_mcp(ws, ["--add-dir", extra]) do |rpc, _notify|
      # Reject parent traversal.
      ok, text = call_execute(rpc, { ops: [{ op: "read", path: "../outside.txt" }] })
      assert_true(!ok && text.include?("escapes workspace"), "parent escape not rejected:\n#{text}")

      # Reject symlink pointing outside workspace for read/edit/write.
      ok, text = call_execute(rpc, { ops: [{ op: "read", path: "escape_link.txt" }] })
      assert_true(!ok && text.include?("escapes workspace"), "symlink read escape not rejected:\n#{text}")

      # Allow rm to unlink a workspace-local symlink without harming external target.
      ok, text = call_execute(rpc, { ops: [{ op: "rm", path: "escape_link.txt" }] })
      assert_true(ok, "rm workspace symlink failed:\n#{text}")
      assert_true(!File.symlink?(escape_link), "symlink should be removed")
      assert_true(File.read(outside) == "top secret\n", "external target must remain untouched!")

      # Reject binary read.
      ok, text = call_execute(rpc, { ops: [{ op: "read", path: "bin.dat" }] })
      assert_true(!ok && text.include?("binary"), "binary file not rejected:\n#{text}")

      # Allow --add-dir read & edit.
      ok, text = call_execute(rpc, {
        ops: [
          { op: "edit", path: File.join(extra, "allowed.txt"), old: "from extra", new: "edited extra" },
          { op: "read", path: File.join(extra, "allowed.txt") },
        ],
      })
      assert_true(ok && text.include?("edited extra"), "--add-dir failed:\n#{text}")

      # Shell timeout kills child process group promptly.
      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      ok, text = call_execute(rpc, {
        ops: [{ op: "shell", command: "sleep 10", timeout_ms: 200 }],
      })
      elapsed = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0
      assert_true(!ok && text.include?("timed out"), "expected shell timeout:\n#{text}")
      assert_true(elapsed < 3.0, "shell timeout took too long: #{elapsed}s")
    end
    puts "security ok"

  else
    abort "unknown suite: #{SUITE}"
  end
end
