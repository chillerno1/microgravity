#!/bin/sh

paste_home=$TEST_WORKDIR/invisible-paste-home
mkdir -p "$paste_home" || exit 1

expect_process "T10.1: invisible pasted characters stay out of terminal rendering" 0 \
    run_with_mock invisible-paste env MICROGRAVITY_HOME="$paste_home" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/invisible-paste-ui.rb" microgravity <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

expect_process "T10.2: editing a paste label removes the whole paste" 0 \
    run_with_mock invisible-paste-edited env MICROGRAVITY_HOME="$paste_home" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/invisible-paste-ui.rb" microgravity edit <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
