#!/bin/sh
# shellcheck disable=SC2154

tools_home=$TEST_WORKDIR/tools-home
mkdir -p "$tools_home" || exit 1

expect_process "T3.1: tool calls and edit diffs stream progress to stderr and answer to stdout" 0 \
    run_with_mock tool-and-diff env MICROGRAVITY_HOME="$tools_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Run tools" <<'STDOUT' 3<<'STDERR'
Edited edit-target.txt
STDOUT

[tool bash] {"command":"echo hi"}
[tool bash completed] hi


[tool edit] {"path":"edit-target.txt"}
[tool edit completed] Edited edit-target.txt
STDERR

expect_process "T3.2: --yolo auto-approves ACP permission requests" 0 \
    run_with_mock permission-allow env MICROGRAVITY_HOME="$tools_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity --yolo "Run with approval" <<'STDOUT' 3<<'STDERR'
Permission granted
STDOUT
STDERR

expect_process "T3.3: non-interactive permission prompt denies cleanly without --yolo" 0 \
    run_with_mock permission-deny env MICROGRAVITY_HOME="$tools_home" \
        PATH="$TEST_BIN_DIR:$PATH" sh -c 'microgravity "Run blocked" </dev/null' <<'STDOUT' 3<<'STDERR'
Permission denied
STDOUT
[permission denied in non-interactive mode: Run shell command; re-run with --yolo to auto-approve]
STDERR

perm_mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
expect_process "T3.4: interactive TUI renders and resolves ACP permission modal" 0 \
    run_with_mock permission-ui env MICROGRAVITY_HOME="$tools_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/permission-ui.rb" microgravity "$perm_mock_dir" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
