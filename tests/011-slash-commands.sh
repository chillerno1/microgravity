#!/bin/sh
# shellcheck disable=SC2154

slash_home=$TEST_WORKDIR/slash-home
mkdir -p "$slash_home" || exit 1

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
expect_process "T11.1: slash commands change effort, mode and model, reset, refuse during a turn and quit" 0 \
    run_with_mock slash-commands env MICROGRAVITY_HOME="$slash_home" PATH="$TEST_BIN_DIR:$PATH" \
        "$RUBY" "$TEST_DIR/slash-commands-ui.rb" microgravity "$mock_dir" <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

switched_file=$(grep -l '"type":"model"' "$slash_home"/conversations/*.jsonl)
[ -f "$switched_file" ] || exit 1
switched_id=$(basename "$switched_file" .jsonl)

expect_process "T11.2: resume continues with the model chosen with /model" 0 \
    run_with_mock model-resume env MICROGRAVITY_HOME="$slash_home" PATH="$TEST_BIN_DIR:$PATH" \
        microgravity resume "$switched_id" After the switch <<'STDOUT' 3<<'STDERR'
Resumed with the new model
STDOUT
STDERR

expect_process "T11.3: resuming with the saved model adds no model record" 0 \
    grep -c '"type":"model"' "$switched_file" <<'STDOUT' 3<<'STDERR'
1
STDOUT
STDERR
