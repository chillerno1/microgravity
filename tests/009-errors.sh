#!/bin/sh

err_home=$TEST_WORKDIR/errors-home
mkdir -p "$err_home" || exit 1

expect_process "T9.1: ACP RPC error on session/prompt fails cleanly" 1 \
    run_with_mock rpc-error env MICROGRAVITY_HOME="$err_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Trigger error" <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: ACP prompt failed: Upstream quota exceeded
STDERR

expect_process "T9.2: ACP subprocess crash surfaces stderr excerpt" 1 \
    run_with_mock crash env MICROGRAVITY_HOME="$err_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Trigger crash" <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: ACP prompt failed: ACP agent process closed its output stream: mock-acp-agent: simulated crash
STDERR

expect_process "T9.3: missing ACP command reports a helpful error" 1 \
    env MICROGRAVITY_HOME="$err_home" MICROGRAVITY_ACP_COMMAND="nonexistent-agy-binary-xyz" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Hello" <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: Could not initialize Antigravity ACP server: ACP agent process closed its output stream: microgravity: failed to execute ACP command 'nonexistent-agy-binary-xyz': ensure Antigravity CLI (agy) is installed and on PATH
STDERR
