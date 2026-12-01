#!/bin/sh

keybindings_home=$TEST_WORKDIR/keybindings-home
mkdir -p "$keybindings_home" || exit 1

expect_process "T8.1: composer keybindings navigate lines and delete words" 0 \
    run_with_mock keybindings env MICROGRAVITY_HOME="$keybindings_home" \
        PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/keybindings-ui.rb" microgravity <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
