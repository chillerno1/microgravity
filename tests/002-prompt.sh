#!/bin/sh
# shellcheck disable=SC2154

prompt_home=$TEST_WORKDIR/prompt-home
mkdir -p "$prompt_home" || exit 1

expect_process "T2.1: one-shot prompt streams Antigravity response" 0 \
    run_with_mock default-prompt env MICROGRAVITY_HOME="$prompt_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Say hello" <<'STDOUT' 3<<'STDERR'
Hello from Antigravity!
STDOUT
STDERR

expect_process "T2.2: --model, --effort and --mode configure the ACP session" 0 \
    run_with_mock configured-prompt env MICROGRAVITY_HOME="$prompt_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        microgravity --model gemini-4-carbon --effort high --mode auto_edit "Check config" <<'STDOUT' 3<<'STDERR'
Configured: gemini-4-carbon high auto_edit
STDOUT
STDERR

expect_process "T2.3: --effort overrides MICROGRAVITY_EFFORT" 0 \
    run_with_mock effort-override env MICROGRAVITY_HOME="$prompt_home" \
        MICROGRAVITY_EFFORT=xhigh PATH="$TEST_BIN_DIR:$PATH" \
        microgravity --effort low "Check effort" <<'STDOUT' 3<<'STDERR'
Effort: low
STDOUT
STDERR

inst_home=$TEST_WORKDIR/instructions-home
mkdir -p "$inst_home" || exit 1
printf 'Always prefer C++23.\n' > "$inst_home/AGENTS.md"
printf 'Override instructions take priority.\n' > "$inst_home/AGENTS.override.md"
inst_mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
mkdir -p "$inst_mock_dir" || exit 1
printf 'Override instructions take priority.\n' > "$inst_mock_dir/expected-instructions.txt"

expect_process "T2.4: AGENTS.override.md is passed via ACP systemPrompt.append" 0 \
    run_with_mock system-prompt-append env MICROGRAVITY_HOME="$inst_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity --no-codemode "Check instructions" <<'STDOUT' 3<<'STDERR'
Instructions received
STDOUT
STDERR

expect_process "T2.5: GEMINI_API_KEY authenticates automatically on -32000" 0 \
    run_with_mock auth-api-key env GEMINI_API_KEY=test-key MICROGRAVITY_HOME="$prompt_home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity "Use api key" <<'STDOUT' 3<<'STDERR'
Authenticated via API key
STDOUT
STDERR
