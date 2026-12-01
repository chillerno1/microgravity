#!/usr/bin/env ruby
# frozen_string_literal: true

require "json"
require "fileutils"
require "open3"

abort "usage: mock-acp-agent.rb SCENARIO MOCK_DIR" unless ARGV.length == 2

SCENARIO, MOCK_DIR = ARGV
FileUtils.mkdir_p(MOCK_DIR)
STDOUT.sync = true
STDERR.sync = true

$write_mutex = Mutex.new
$state_mutex = Mutex.new
$state_cv = ConditionVariable.new

$current_model = "gemini-4-neon"
$current_effort = "medium"
$current_mode = "default"
$authenticated = !%w[auth-required auth-api-key].include?(SCENARIO)
$session_counter = 0
$active_session_id = nil
$prompt_count = 0
$cancelled_sessions = {}
$pending_client_responses = {}
$next_server_req_id = 100
$session_mcp_servers = []
$errors = []

def record_error(msg)
  $errors << msg
  File.open(File.join(MOCK_DIR, "agent.errors"), "a") { |f| f.puts(msg) }
end

def send_json(obj)
  $write_mutex.synchronize do
    STDOUT.puts(JSON.generate(obj))
    STDOUT.flush
  end
rescue Errno::EPIPE, IOError
  nil
end

def send_result(id, result)
  send_json({ jsonrpc: "2.0", id: id, result: result })
end

def send_error(id, code, message, data = nil)
  err = { code: code, message: message }
  err[:data] = data unless data.nil?
  send_json({ jsonrpc: "2.0", id: id, error: err })
end

def send_notification(method, params)
  send_json({ jsonrpc: "2.0", method: method, params: params })
end

def send_session_update(session_id, update)
  send_notification("session/update", { sessionId: session_id, update: update })
end

def call_client(method, params)
  req_id = nil
  $state_mutex.synchronize do
    req_id = "srv-#{$next_server_req_id}"
    $next_server_req_id += 1
    $pending_client_responses[req_id] = nil
  end
  send_json({ jsonrpc: "2.0", id: req_id, method: method, params: params })
  $state_mutex.synchronize do
    $state_cv.wait($state_mutex) until !$pending_client_responses[req_id].nil?
    $pending_client_responses.delete(req_id)
  end
end

def config_options
  [
    {
      id: "model",
      name: "Model",
      category: "model",
      type: "select",
      currentValue: $current_model,
      options: [
        { value: "gemini-4-neon", name: "Gemini 4 Neon" },
        { value: "gemini-4-carbon", name: "Gemini 4 Carbon" },
        { value: "gemini-4-hydrogen", name: "Gemini 4 Hydrogen" },
      ],
    },
    {
      id: "thought_level",
      name: "Thinking level",
      category: "thought_level",
      type: "select",
      currentValue: $current_effort,
      options: [
        { value: "low", name: "Low" },
        { value: "medium", name: "Medium" },
        { value: "high", name: "High" },
        { value: "xhigh", name: "Extra" },
        { value: "max", name: "Max" },
      ],
    },
    {
      id: "mode",
      name: "Mode",
      category: "mode",
      type: "select",
      currentValue: $current_mode,
      options: [
        { value: "default", name: "Default", description: "Ask before running tools" },
        { value: "auto_edit", name: "Auto edit", description: "Auto-approve file edits" },
        { value: "plan", name: "Plan", description: "Read-only planning mode" },
        { value: "yolo", name: "YOLO", description: "Auto-approve all tools" },
      ],
    },
  ]
end

def extract_prompt_text(params)
  blocks = params["prompt"] || []
  blocks.select { |b| b["type"] == "text" }.map { |b| b["text"].to_s }.join
end

def handle_prompt(id, params)
  session_id = params["sessionId"]
  text = extract_prompt_text(params)
  $prompt_count += 1
  turn_num = $prompt_count
  $state_mutex.synchronize { $cancelled_sessions.delete(session_id) }

  case SCENARIO
  when "default-prompt"
    send_session_update(session_id, { sessionUpdate: "agent_thought_chunk", content: { type: "text", text: "Planning response..." } })
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Hello from " } })
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Antigravity!" } })
    send_session_update(session_id, { sessionUpdate: "usage_update", used: 120, size: 1000000 })
    send_result(id, { stopReason: "end_turn" })

  when "configured-prompt"
    unless $current_model == "gemini-4-carbon" && $current_effort == "high" && $current_mode == "auto_edit"
      record_error("unexpected config: model=#{$current_model} effort=#{$current_effort} mode=#{$current_mode}")
    end
    reply = "Configured: #{$current_model} #{$current_effort} #{$current_mode}"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: reply } })
    send_result(id, { stopReason: "end_turn" })

  when "effort-override"
    unless $current_effort == "low"
      record_error("expected effort=low, got #{$current_effort}")
    end
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Effort: #{$current_effort}" } })
    send_result(id, { stopReason: "end_turn" })

  when "system-prompt-append"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Instructions received" } })
    send_result(id, { stopReason: "end_turn" })

  when "auth-api-key"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Authenticated via API key" } })
    send_result(id, { stopReason: "end_turn" })

  when "tool-and-diff"
    send_session_update(session_id, {
      sessionUpdate: "tool_call",
      toolCallId: "call_bash_1",
      title: "Run command",
      kind: "execute",
      status: "in_progress",
      rawInput: { command: "echo hi" },
    })
    send_session_update(session_id, {
      sessionUpdate: "tool_call_update",
      toolCallId: "call_bash_1",
      status: "completed",
      rawOutput: { combinedOutput: "hi\n", exitCode: 0 },
    })
    send_session_update(session_id, {
      sessionUpdate: "tool_call",
      toolCallId: "call_edit_1",
      title: "edit",
      kind: "edit",
      status: "in_progress",
      rawInput: { path: "edit-target.txt" },
    })
    send_session_update(session_id, {
      sessionUpdate: "tool_call_update",
      toolCallId: "call_edit_1",
      status: "completed",
      content: [
        {
          type: "diff",
          path: "edit-target.txt",
          oldText: "line one\nline two\nline three\n",
          newText: "line one\nline two changed\nline three\n",
        },
      ],
    })
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Edited edit-target.txt" } })
    send_result(id, { stopReason: "end_turn" })

  when "permission-allow"
    resp = call_client("session/request_permission", {
      sessionId: session_id,
      toolCall: { toolCallId: "call_perm_1", title: "Run shell command", kind: "execute", rawInput: { command: "echo ok" } },
      options: [
        { optionId: "allow-once", name: "Allow once", kind: "allow_once" },
        { optionId: "allow-always", name: "Allow always", kind: "allow_always" },
        { optionId: "reject-once", name: "Deny", kind: "reject_once" },
      ],
    })
    chosen = resp.dig("result", "outcome", "optionId")
    record_error("expected allow-once, got #{resp.inspect}") unless chosen == "allow-once"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Permission granted" } })
    send_result(id, { stopReason: "end_turn" })

  when "permission-deny"
    resp = call_client("session/request_permission", {
      sessionId: session_id,
      toolCall: { toolCallId: "call_perm_2", title: "Run shell command", kind: "execute", rawInput: { command: "echo blocked" } },
      options: [
        { optionId: "allow-once", name: "Allow once", kind: "allow_once" },
        { optionId: "reject-once", name: "Deny", kind: "reject_once" },
      ],
    })
    outcome = resp.dig("result", "outcome", "outcome")
    chosen = resp.dig("result", "outcome", "optionId")
    record_error("expected reject-once or cancelled, got #{resp.inspect}") unless chosen == "reject-once" || outcome == "cancelled"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Permission denied" } })
    send_result(id, { stopReason: "end_turn" })

  when "permission-ui"
    resp = call_client("session/request_permission", {
      sessionId: session_id,
      toolCall: { toolCallId: "call_perm_ui", title: "Run command", kind: "execute", rawInput: { command: "ls -la" } },
      options: [
        { optionId: "allow-once", name: "Allow once", kind: "allow_once" },
        { optionId: "allow-always", name: "Allow always", kind: "allow_always" },
        { optionId: "reject-once", name: "Deny", kind: "reject_once" },
      ],
    })
    chosen = resp.dig("result", "outcome", "optionId").to_s
    File.write(File.join(MOCK_DIR, "decision.txt"), chosen)
    record_error("expected allow-always, got #{chosen.inspect}") unless chosen == "allow-always"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Approved via TUI" } })
    send_result(id, { stopReason: "end_turn" })
    File.write(File.join(MOCK_DIR, "done.txt"), "done\n")

  when "resume-session"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Resumed: #{text}" } })
    send_result(id, { stopReason: "end_turn" })

  when "model-resume"
    unless $current_model == "gemini-4-carbon"
      record_error("expected resumed model gemini-4-carbon, got #{$current_model}")
    end
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Resumed with the new model" } })
    send_result(id, { stopReason: "end_turn" })

  when "interrupt-headless"
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Partial\n" } })
    File.write(File.join(MOCK_DIR, "interrupt-ready"), "ready\n")
    $state_mutex.synchronize do
      $state_cv.wait($state_mutex, 10) until $cancelled_sessions[session_id]
    end
    if $cancelled_sessions[session_id]
      send_result(id, { stopReason: "cancelled" })
    else
      record_error("did not receive session/cancel")
      send_result(id, { stopReason: "end_turn" })
    end

  when "interrupt-continue"
    if turn_num == 1
      send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Partial answer" } })
      File.write(File.join(MOCK_DIR, "interrupt-ready"), "ready\n")
      $state_mutex.synchronize do
        $state_cv.wait($state_mutex, 10) until $cancelled_sessions[session_id]
      end
      if $cancelled_sessions[session_id]
        send_result(id, { stopReason: "cancelled" })
      else
        record_error("did not receive session/cancel")
        send_result(id, { stopReason: "end_turn" })
      end
    else
      record_error("expected continue, got #{text.inspect}") unless text == "continue"
      File.write(File.join(MOCK_DIR, "continued"), "continued\n")
      send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Continued partial answer" } })
      send_result(id, { stopReason: "end_turn" })
    end

  when "slash-commands"
    if turn_num == 1
      record_error("turn 1 expected effort=high, got #{$current_effort}") unless $current_effort == "high"
      record_error("turn 1 expected text='/etc/hosts is fine', got #{text.inspect}") unless text == "/etc/hosts is fine"
      File.write(File.join(MOCK_DIR, "request-1.txt"), text)
      sleep 0.4
      send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "First reply" } })
      send_result(id, { stopReason: "end_turn" })
    elsif turn_num == 2
      record_error("turn 2 expected text='second', got #{text.inspect}") unless text == "second"
      File.write(File.join(MOCK_DIR, "request-2.txt"), text)
      send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Second reply" } })
      send_result(id, { stopReason: "end_turn" })
    elsif turn_num == 3
      record_error("turn 3 expected model=gemini-4-carbon, got #{$current_model}") unless $current_model == "gemini-4-carbon"
      record_error("turn 3 expected effort=low, got #{$current_effort}") unless $current_effort == "low"
      record_error("turn 3 expected text='third', got #{text.inspect}") unless text == "third"
      File.write(File.join(MOCK_DIR, "request-3.txt"), text)
      send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Third reply" } })
      send_result(id, { stopReason: "end_turn" })
    else
      send_result(id, { stopReason: "end_turn" })
    end

  when "paste"
    expected = "before\n#{"x" * 1001}\nafter"
    record_error("paste mismatch: len=#{text.length}") unless text == expected
    File.write(File.join(MOCK_DIR, "verified"), "ok\n")
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Paste ok" } })
    send_result(id, { stopReason: "end_turn" })

  when "keybindings"
    expected = "alpha t1op\nmiddle2D\nbottom3"
    record_error("keybindings mismatch: got #{text.inspect}") unless text == expected
    File.write(File.join(MOCK_DIR, "verified"), "ok\n")
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Keys ok" } })
    send_result(id, { stopReason: "end_turn" })

  when "invisible-paste"
    expected = "before\u200bafter"
    record_error("invisible-paste mismatch: got #{text.inspect}") unless text == expected
    File.write(File.join(MOCK_DIR, "verified"), "ok\n")
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Invisible ok" } })
    send_result(id, { stopReason: "end_turn" })

  when "invisible-paste-edited"
    expected = "replacement"
    record_error("invisible-paste-edited mismatch: got #{text.inspect}") unless text == expected
    File.write(File.join(MOCK_DIR, "verified"), "ok\n")
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Edited ok" } })
    send_result(id, { stopReason: "end_turn" })

  when "serve-edit-and-permission"
    send_session_update(session_id, { sessionUpdate: "agent_thought_chunk", content: { type: "text", text: "Checking edit" } })
    resp = call_client("session/request_permission", {
      sessionId: session_id,
      toolCall: { toolCallId: "call_edit", title: "Edit file", kind: "edit", rawInput: { path: "edit-target.txt" } },
      options: [
        { optionId: "allow-once", name: "Allow once", kind: "allow_once" },
        { optionId: "reject-once", name: "Deny", kind: "reject_once" },
      ],
    })
    chosen = resp.dig("result", "outcome", "optionId")
    record_error("serve expected allow-once, got #{resp.inspect}") unless chosen == "allow-once"
    send_session_update(session_id, {
      sessionUpdate: "tool_call",
      toolCallId: "call_edit",
      title: "edit",
      kind: "edit",
      status: "in_progress",
      rawInput: { path: "edit-target.txt" },
    })
    send_session_update(session_id, {
      sessionUpdate: "tool_call_update",
      toolCallId: "call_edit",
      status: "completed",
      content: [
        {
          type: "diff",
          path: "edit-target.txt",
          oldText: "line one\nline two\nline three\n",
          newText: "line one\nline two changed\nline three\n",
        },
      ],
    })
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Edited edit-target.txt" } })
    send_result(id, { stopReason: "end_turn" })

  when "codemode-e2e"
    cm = $session_mcp_servers.find { |s| s["name"] == "codemode" }
    if cm.nil?
      record_error("codemode-e2e: missing codemode entry in mcpServers: #{$session_mcp_servers.inspect}")
      send_result(id, { stopReason: "end_turn" })
      return
    end
    batch_args = {
      blobs: {
        old_line: "status = \"old\"\n",
        new_line: "status = \"new\"\n",
        created: "hello from codemode\n",
      },
      ops: [
        { op: "rm", path: "legacy.txt" },
        { op: "edit", path: "config.txt", old_blob: "old_line", new_blob: "new_line" },
        { op: "write", path: "nested/out.txt", content_blob: "created" },
        { op: "shell", command: "cat config.txt nested/out.txt" },
      ],
    }
    send_session_update(session_id, {
      sessionUpdate: "tool_call",
      toolCallId: "call_cm_1",
      title: "Running mcp_codemode_execute",
      kind: "other",
      status: "in_progress",
      rawInput: batch_args,
      _meta: { is_mcp_tool_call: true },
    })

    mcp_out = ""
    mcp_ok = false
    Open3.popen2(cm["command"], *(cm["args"] || [])) do |stdin, stdout, wait_thr|
      stdin.puts(JSON.generate({
        jsonrpc: "2.0",
        id: 1,
        method: "initialize",
        params: { protocolVersion: "2025-03-26", capabilities: {}, clientInfo: { name: "mock-acp", version: "1.0" } },
      }))
      init_resp = JSON.parse(stdout.gets || "{}")
      record_error("MCP initialize failed: #{init_resp.inspect}") unless init_resp.dig("result", "capabilities", "tools")

      stdin.puts(JSON.generate({ jsonrpc: "2.0", method: "notifications/initialized" }))
      stdin.puts(JSON.generate({ jsonrpc: "2.0", id: 2, method: "tools/list", params: {} }))
      list_resp = JSON.parse(stdout.gets || "{}")
      tools = list_resp.dig("result", "tools") || []
      record_error("MCP tools/list missing execute: #{tools.inspect}") unless tools.any? { |t| t["name"] == "execute" }

      stdin.puts(JSON.generate({
        jsonrpc: "2.0",
        id: 3,
        method: "tools/call",
        params: { name: "execute", arguments: batch_args },
      }))
      call_resp = JSON.parse(stdout.gets || "{}")
      mcp_out = call_resp.dig("result", "content", 0, "text").to_s
      mcp_ok = call_resp.dig("result", "isError") == false
      stdin.close
      wait_thr.value
    end

    send_session_update(session_id, {
      sessionUpdate: "tool_call_update",
      toolCallId: "call_cm_1",
      status: mcp_ok ? "completed" : "failed",
      content: [{ type: "content", content: { type: "text", text: mcp_out } }],
      _meta: { is_mcp_tool_call: true },
    })
    send_session_update(session_id, {
      sessionUpdate: "agent_message_chunk",
      content: { type: "text", text: mcp_ok ? "Code Mode batch succeeded" : "Code Mode batch failed" },
    })
    send_result(id, { stopReason: "end_turn" })

  when "codemode-ui"
    batch_args = {
      ops: [
        { op: "rm", path: "old.ts" },
        { op: "edit", path: "app.ts", old: "a", new: "b" },
        { op: "shell", command: "make test" },
      ],
    }
    resp = call_client("session/request_permission", {
      sessionId: session_id,
      toolCall: {
        toolCallId: "call_cm_perm",
        title: "Run mcp_codemode_execute?",
        kind: "other",
        rawInput: batch_args,
      },
      options: [
        { optionId: "allow-once", name: "Allow once", kind: "allow_once" },
        { optionId: "reject-once", name: "Deny", kind: "reject_once" },
      ],
    })
    chosen = resp.dig("result", "outcome", "optionId")
    record_error("codemode-ui expected allow-once, got #{resp.inspect}") unless chosen == "allow-once"
    send_session_update(session_id, {
      sessionUpdate: "tool_call",
      toolCallId: "call_cm_perm",
      title: "Running mcp_codemode_execute",
      kind: "other",
      status: "in_progress",
      rawInput: batch_args,
    })
    trace_text = "✓ rm old.ts\n✓ edit app.ts (+2 -1)\n✓ shell [make test] (exit 0, 12ms)\n\n--- shell [make test] ---\n42 tests passed\ndetail line two"
    send_session_update(session_id, {
      sessionUpdate: "tool_call_update",
      toolCallId: "call_cm_perm",
      status: "completed",
      content: [{ type: "content", content: { type: "text", text: trace_text } }],
    })
    send_session_update(session_id, {
      sessionUpdate: "agent_message_chunk",
      content: { type: "text", text: "Batch complete" },
    })
    send_result(id, { stopReason: "end_turn" })
    File.write(File.join(MOCK_DIR, "done.txt"), "ok\n")

  when "codemode-soft", "codemode-strict", "codemode-off"
    send_session_update(session_id, {
      sessionUpdate: "agent_message_chunk",
      content: { type: "text", text: "Mode checked: #{SCENARIO}" },
    })
    send_result(id, { stopReason: "end_turn" })

  when "crash"
    STDERR.puts("mock-acp-agent: simulated crash")
    exit 1

  when "rpc-error"
    send_error(id, -32001, "Upstream quota exceeded")

  else
    send_session_update(session_id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: "Echo: #{text}" } })
    send_result(id, { stopReason: "end_turn" })
  end
end

worker_threads = []

STDIN.each_line do |raw|
  line = raw.strip
  next if line.empty?

  msg = JSON.parse(line)
  id = msg["id"]
  method = msg["method"]
  params = msg["params"] || {}

  if method.nil? && !id.nil?
    $state_mutex.synchronize do
      $pending_client_responses[id.to_s] = msg
      $state_cv.broadcast
    end
    next
  end

  case method
  when "initialize"
    send_result(id, {
      protocolVersion: 1,
      agentCapabilities: {
        loadSession: true,
        sessionCapabilities: {
          resume: {},
          close: {},
          load: {},
          list: {},
          additionalDirectories: {},
        },
        auth: { logout: {} },
        _meta: { antigravity: { tier: true, systemPrompt: { append: true } } },
      },
      agentInfo: { name: "Antigravity ACP Server", version: "1.5.20" },
      authMethods: [
        { id: "oauth-personal", name: "Log in with Google" },
        { id: "gemini-api-key", name: "Gemini API key" },
      ],
    })

  when "authenticate"
    if SCENARIO == "auth-api-key" && params["methodId"] == "gemini-api-key"
      $authenticated = true
      send_result(id, {})
    else
      send_error(id, -32000, "Unsupported auth method")
    end

  when "logout"
    File.write(File.join(MOCK_DIR, "logged-out"), "yes\n")
    send_result(id, {})

  when "session/list"
    send_result(id, {
      sessions: [
        { sessionId: "agy-sess-001", cwd: "/tmp/proj-a", title: "Fix parser", updatedAt: "2026-12-01T00:00:00Z" },
        { sessionId: "agy-sess-002", cwd: "/tmp/proj-b", title: "Add tests", updatedAt: "2026-12-01T01:00:00Z" },
      ],
    })

  when "session/new"
    unless $authenticated
      send_error(id, -32000, "Authentication required")
      next
    end
    $session_mcp_servers = params["mcpServers"] || []
    if SCENARIO == "system-prompt-append"
      appended = params.dig("_meta", "antigravity", "systemPrompt", "append")
      expected = File.read(File.join(MOCK_DIR, "expected-instructions.txt"))
      record_error("systemPrompt.append mismatch: got #{appended.inspect}, expected #{expected.inspect}") unless appended == expected
    elsif SCENARIO == "codemode-soft"
      cm = $session_mcp_servers.find { |s| s["name"] == "codemode" }
      record_error("codemode-soft missing codemode mcpServer") if cm.nil?
      appended = params.dig("_meta", "antigravity", "systemPrompt", "append").to_s
      record_error("codemode-soft missing Code Mode instructions") unless appended.include?("Code Mode is enabled")
      record_error("codemode-soft missing AGENTS.override.md text") unless appended.include?("Override rule.")
      disabled = params.dig("_meta", "antigravity", "disabledTools")
      record_error("codemode-soft should not disable tools: #{disabled.inspect}") unless disabled.nil?
    elsif SCENARIO == "codemode-strict"
      cm = $session_mcp_servers.find { |s| s["name"] == "codemode" }
      record_error("codemode-strict missing codemode mcpServer") if cm.nil?
      appended = params.dig("_meta", "antigravity", "systemPrompt", "append").to_s
      record_error("codemode-strict missing strict instructions") unless appended.include?("Code Mode (strict)")
      disabled = params.dig("_meta", "antigravity", "disabledTools")
      expected_disabled = %w[edit_file write_file run_command]
      record_error("codemode-strict disabledTools mismatch: #{disabled.inspect}") unless disabled == expected_disabled
    elsif SCENARIO == "codemode-off"
      record_error("codemode-off should send empty mcpServers, got #{$session_mcp_servers.inspect}") unless $session_mcp_servers.empty?
      appended = params.dig("_meta", "antigravity", "systemPrompt", "append").to_s
      record_error("codemode-off should not include Code Mode instructions: #{appended.inspect}") if appended.include?("Code Mode")
      disabled = params.dig("_meta", "antigravity", "disabledTools")
      record_error("codemode-off should not disable tools: #{disabled.inspect}") unless disabled.nil?
    end
    $session_counter += 1
    $active_session_id = "11111111-2222-4333-8444-55555555555#{$session_counter}"
    send_result(id, {
      sessionId: $active_session_id,
      configOptions: config_options,
    })

  when "session/resume", "session/load"
    unless $authenticated
      send_error(id, -32000, "Authentication required")
      next
    end
    $active_session_id = params["sessionId"]
    File.write(File.join(MOCK_DIR, "resumed-id.txt"), $active_session_id.to_s)
    send_result(id, {
      configOptions: config_options,
    })

  when "session/close"
    send_result(id, {})

  when "session/set_config_option"
    cid = params["configId"]
    val = params["value"]
    case cid
    when "model"
      $current_model = val
    when "thought_level"
      $current_effort = val
    when "mode"
      $current_mode = val
    end
    send_result(id, { configOptions: config_options })

  when "session/cancel"
    sid = params["sessionId"]
    $state_mutex.synchronize do
      $cancelled_sessions[sid] = true
      $state_cv.broadcast
    end

  when "session/prompt"
    worker_threads << Thread.new { handle_prompt(id, params) }

  else
    send_error(id, -32601, "Method not found: #{method}") if id
  end
end

worker_threads.each(&:join)
exit($errors.empty? ? 0 : 1)
