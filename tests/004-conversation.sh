#!/bin/sh

conv_home=$TEST_WORKDIR/conv-home
conv_project=$TEST_WORKDIR/conv-project
mkdir -p "$conv_home" "$conv_project" || exit 1
case_cwd=$(CDPATH='' cd "$conv_project" && pwd -P) || exit 1

expect_process "T4.1: one-shot prompt persists local conversation mirror" 0 \
    run_with_mock tool-and-diff env MICROGRAVITY_HOME="$conv_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "First turn" <<'STDOUT' 3<<'STDERR'
Edited edit-target.txt
STDOUT

[tool bash] {"command":"echo hi"}
[tool bash completed] hi


[tool edit] {"path":"edit-target.txt"}
[tool edit completed] Edited edit-target.txt
STDERR

conv_file=$(find "$conv_home/conversations" -maxdepth 1 -name '*.jsonl' -type f | head -n 1)
[ -f "$conv_file" ] || exit 1
conv_id=$(basename "$conv_file" .jsonl)

# shellcheck disable=SC2016
expect_process "T4.2: list shows saved local conversations" 0 \
    sh -c 'MICROGRAVITY_HOME="$1" PATH="$2:$PATH" microgravity list | awk -F "\t" "{print \$1 \"\t\" \$3 \"\t\" \$4}"' \
    list-check "$conv_home" "$TEST_BIN_DIR" <<STDOUT 3<<'STDERR'
$conv_id	gemini-4-neon	$case_cwd
STDOUT
STDERR

expect_process "T4.3: show displays saved user, tool, and assistant history" 0 \
    env MICROGRAVITY_HOME="$conv_home" PATH="$TEST_BIN_DIR:$PATH" \
        microgravity show "$conv_id" <<'STDOUT' 3<<'STDERR'
user: First turn
tool bash: {"command":"echo hi"}
tool output call_bash_1: hi

tool edit: {"path":"edit-target.txt"}
tool output call_edit_1: Edited edit-target.txt
assistant: Edited edit-target.txt
STDOUT
STDERR

expect_process "T4.4: resume continues the saved ACP session" 0 \
    run_with_mock resume-session env MICROGRAVITY_HOME="$conv_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        microgravity resume "$conv_id" "Follow up" <<'STDOUT' 3<<'STDERR'
Resumed: Follow up
STDOUT
STDERR

expect_process "T4.5: resume works for a remote-only Antigravity session ID" 0 \
    run_with_mock resume-session env MICROGRAVITY_HOME="$conv_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        microgravity resume "agy-remote-only-42" "Remote follow up" <<'STDOUT' 3<<'STDERR'
Resumed: Remote follow up
STDOUT
STDERR

expect_process "T4.6: options after resume ID are parsed as flags instead of prompt text" 0 \
    run_with_mock permission-allow env MICROGRAVITY_HOME="$conv_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        microgravity resume "$conv_id" --yolo "Continue with approval" <<'STDOUT' 3<<'STDERR'
Permission granted
STDOUT
STDERR

# shellcheck disable=SC2034
case_cwd=$ROOT_DIR
