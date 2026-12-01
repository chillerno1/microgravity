#!/bin/sh
# shellcheck disable=SC2154,SC2016

int_home=$TEST_WORKDIR/interrupt-home
mkdir -p "$int_home" || exit 1

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
expect_process "T5.1: SIGTERM sends session/cancel during headless prompt" 1 \
    run_with_mock interrupt-headless env MICROGRAVITY_HOME="$int_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        sh -c '
            microgravity "Long task" &
            pid=$!
            attempt=0
            while [ ! -f "$1/interrupt-ready" ]; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 500 ] || exit 1
                sleep 0.01
            done
            kill -TERM "$pid"
            wait "$pid"
        ' interrupt-headless "$mock_dir" <<'STDOUT' 3<<'STDERR'
Partial
STDOUT
Agent failed: Antigravity turn was interrupted
STDERR

ui_mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
expect_process "T5.2: Esc interrupts an interactive turn and continues the session" 0 \
    run_with_mock interrupt-continue env MICROGRAVITY_HOME="$int_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/interrupt-ui.rb" microgravity "Start interrupt test" \
            "$ui_mock_dir/interrupt-ready" "$ui_mock_dir/continued" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
