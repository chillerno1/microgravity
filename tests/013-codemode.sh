#!/bin/sh
# shellcheck disable=SC2154

expect_process "T13.1: mcp-codemode handles MCP initialize, ping, tools/list, and errors" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" protocol <<'STDOUT' 3<<'STDERR'
protocol ok
STDOUT
STDERR

expect_process "T13.2: mcp-codemode batches rm, multi-hunk edit with blobs, write, read, and shell" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" refactor <<'STDOUT' 3<<'STDERR'
refactor ok
STDOUT
STDERR

expect_process "T13.3: mcp-codemode rolls back staged edits with zero disk writes on failure" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" rollback-staged <<'STDOUT' 3<<'STDERR'
rollback-staged ok
STDOUT
STDERR

expect_process "T13.4: mcp-codemode rolls back committed files and permissions after mid-batch failure" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" rollback-committed <<'STDOUT' 3<<'STDERR'
rollback-committed ok
STDOUT
STDERR

expect_process "T13.5: mcp-codemode honors default shell failure, rollback_on_shell_fail, and allow_fail" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" shell-policy <<'STDOUT' 3<<'STDERR'
shell-policy ok
STDOUT
STDERR

expect_process "T13.6: mcp-codemode chains glob, grep, edit, and read via as/files_from" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" pipeline <<'STDOUT' 3<<'STDERR'
pipeline ok
STDOUT
STDERR

expect_process "T13.7: mcp-codemode enforces workspace confinement, symlink safety, --add-dir, binary checks, and timeouts" 0 \
    "$RUBY" "$TEST_DIR/codemode-mcp.rb" "$APP" security <<'STDOUT' 3<<'STDERR'
security ok
STDOUT
STDERR

# T13.8: End-to-end ACP session/new -> self-hosted mcpServers -> real microgravity mcp-codemode execution
cm_home=$TEST_WORKDIR/codemode-home
cm_ws=$TEST_WORKDIR/codemode-e2e-ws
cm_e2e_mock=$TEST_WORKDIR/mock-codemode-e2e
mkdir -p "$cm_home" "$cm_ws" "$cm_e2e_mock" || exit 1
printf 'legacy\n' > "$cm_ws/legacy.txt"
printf 'status = "old"\n' > "$cm_ws/config.txt"

run_codemode_e2e() {
    out=$(MICROGRAVITY_HOME="$1" MICROGRAVITY_ACP_COMMAND="$5" \
        MICROGRAVITY_ACP_ARGS="$6 codemode-e2e $7" \
        PATH="$2:$PATH" microgravity "Run batch" 2>"$3/stderr.txt")
    rc=$?
    [ "$rc" -eq 0 ] || { cat "$3/stderr.txt" >&2; return "$rc"; }
    if [ -s "$7/agent.errors" ]; then cat "$7/agent.errors" >&2; return 1; fi
    [ "$out" = "Code Mode batch succeeded" ] || { printf 'unexpected stdout: %s\n' "$out" >&2; return 1; }
    [ ! -e "$4/legacy.txt" ] || { printf 'legacy.txt not deleted\n' >&2; return 1; }
    grep -q 'status = "new"' "$4/config.txt" || { printf 'config.txt not updated\n' >&2; return 1; }
    grep -q 'hello from codemode' "$4/nested/out.txt" || { printf 'nested/out.txt missing\n' >&2; return 1; }
    grep -q '\[tool execute\] 4 ops: rm legacy.txt, edit config.txt, write nested/out.txt, shell \[cat config.txt nested/out.txt\]' "$3/stderr.txt" || {
        printf 'stderr missing execute summary:\n' >&2
        cat "$3/stderr.txt" >&2
        return 1
    }
    printf 'e2e ok\n'
}

saved_cwd=$case_cwd
case_cwd=$cm_ws
expect_process "T13.8: ACP session injects self-hosted codemode MCP server and executes real batch end-to-end" 0 \
    run_codemode_e2e "$cm_home" "$TEST_BIN_DIR" "$TEST_WORKDIR" "$cm_ws" "$RUBY" "$MOCK_AGENT" "$cm_e2e_mock" <<'STDOUT' 3<<'STDERR'
e2e ok
STDOUT
STDERR
case_cwd=$saved_cwd

# T13.9: Verify soft (default), strict (disabledTools), and off (--no-codemode / MICROGRAVITY_CODEMODE)
cm_inst_home=$TEST_WORKDIR/codemode-inst-home
mkdir -p "$cm_inst_home" || exit 1
printf 'Override rule.\n' > "$cm_inst_home/AGENTS.override.md"

expect_process "T13.9a: default soft Code Mode combines AGENTS.override.md with Code Mode prompt" 0 \
    run_with_mock codemode-soft env -u MICROGRAVITY_CODEMODE MICROGRAVITY_HOME="$cm_inst_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Check soft" <<'STDOUT' 3<<'STDERR'
Mode checked: codemode-soft
STDOUT
STDERR

expect_process "T13.9b: --codemode=strict sends disabledTools and strict prompt" 0 \
    run_with_mock codemode-strict env -u MICROGRAVITY_CODEMODE MICROGRAVITY_HOME="$cm_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity --codemode=strict "Check strict" <<'STDOUT' 3<<'STDERR'
Mode checked: codemode-strict
STDOUT
STDERR

expect_process "T13.9c: MICROGRAVITY_CODEMODE=off disables Code Mode cleanly" 0 \
    run_with_mock codemode-off env MICROGRAVITY_CODEMODE=off MICROGRAVITY_HOME="$cm_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Check off" <<'STDOUT' 3<<'STDERR'
Mode checked: codemode-off
STDOUT
STDERR

# T13.10: Interactive TUI Code Mode permission summary, Execute tree, Ctrl+T expand, and /status
run_codemode_ui() {
    env -u MICROGRAVITY_CODEMODE MICROGRAVITY_HOME="$1" \
        MICROGRAVITY_ACP_COMMAND="$2" \
        MICROGRAVITY_ACP_ARGS="$3 codemode-ui $4" \
        "$2" "$5/codemode-ui.rb" "$6" "$4"
    rc=$?
    if [ -s "$4/agent.errors" ]; then cat "$4/agent.errors" >&2; return 1; fi
    return "$rc"
}

cm_ui_mock=$TEST_WORKDIR/mock-codemode-ui
mkdir -p "$cm_ui_mock" || exit 1
expect_process "T13.10: interactive TUI renders Execute tree, permission summary, Ctrl+T expand, and /status" 0 \
    run_codemode_ui "$cm_home" "$RUBY" "$MOCK_AGENT" "$cm_ui_mock" "$TEST_DIR" "$APP" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
