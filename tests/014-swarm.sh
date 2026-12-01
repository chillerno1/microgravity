#!/bin/sh
# shellcheck disable=SC2154

# T14.1: mcp-swarm CLI validation
expect_process "T14.1: mcp-swarm requires --socket and --member" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity mcp-swarm <<'STDOUT' 3<<'STDERR'
STDOUT
mcp-swarm requires --socket PATH
STDERR

expect_process "T14.2: mcp-swarm rejects missing --member" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity mcp-swarm --socket /tmp/nope.sock <<'STDOUT' 3<<'STDERR'
STDOUT
mcp-swarm requires --member NAME
STDERR

# Helper: create a clean temporary git repository with one commit.
init_swarm_repo() {
    repo_dir=$1
    mkdir -p "$repo_dir" || return 1
    git -C "$repo_dir" init -q || return 1
    printf 'base line\n' > "$repo_dir/shared.txt" || return 1
    git -C "$repo_dir" add shared.txt || return 1
    git -C "$repo_dir" -c user.name=Test -c user.email=test@local commit -q -m "initial commit" || return 1
}

# T14.3: Full end-to-end Swarm lifecycle (spawn worktree + inherit, auto-approve,
# max-workers cap, wait, wake via swarm_post, auto-post, auto-commit merge, kill, board.jsonl).
run_swarm_e2e() {
    home_dir=$1
    bin_dir=$2
    work_dir=$3
    repo_dir=$4
    ruby_bin=$5
    mock_script=$6
    mock_dir=$7

    init_swarm_repo "$repo_dir" || return 1
    out=$(cd "$repo_dir" && MICROGRAVITY_HOME="$home_dir" MICROGRAVITY_ACP_COMMAND="$ruby_bin" \
        MICROGRAVITY_ACP_ARGS="$mock_script swarm-e2e $mock_dir" \
        PATH="$bin_dir:$PATH" microgravity swarm --max-workers 2 "Run swarm e2e" 2>"$work_dir/swarm-e2e.err")
    rc=$?
    [ "$rc" -eq 0 ] || { cat "$work_dir/swarm-e2e.err" >&2; return "$rc"; }
    if [ -s "$mock_dir/agent.errors" ]; then cat "$mock_dir/agent.errors" >&2; return 1; fi
    [ "$out" = "Swarm e2e complete" ] || { printf 'unexpected stdout: %s\n' "$out" >&2; return 1; }

    # Verify merged file contains both turns from w1.
    grep -qx 'line one' "$repo_dir/feature.txt" || { printf 'missing line one in feature.txt\n' >&2; return 1; }
    grep -qx 'line two' "$repo_dir/feature.txt" || { printf 'missing line two in feature.txt\n' >&2; return 1; }

    # Verify main checkout is clean, no extra worktrees remain, and swarm branch was deleted.
    dirty=$(git -C "$repo_dir" status --porcelain)
    [ -z "$dirty" ] || { printf 'main checkout dirty after swarm_merge:\n%s\n' "$dirty" >&2; return 1; }
    wt_count=$(git -C "$repo_dir" worktree list --porcelain | grep -c '^worktree ')
    [ "$wt_count" -eq 1 ] || { printf 'stale git worktrees left behind: %s\n' "$wt_count" >&2; return 1; }
    swarm_branches=$(git -C "$repo_dir" branch --list 'swarm/*')
    [ -z "$swarm_branches" ] || { printf 'swarm branch not cleaned up: %s\n' "$swarm_branches" >&2; return 1; }

    # Verify board.jsonl persisted under MICROGRAVITY_HOME/swarms/.
    board_file=$(find "$home_dir/swarms" -name board.jsonl 2>/dev/null | head -n 1)
    [ -f "$board_file" ] || { printf 'missing board.jsonl under %s/swarms\n' "$home_dir" >&2; return 1; }
    grep -q 'w1 wrote feature.txt' "$board_file" || { printf 'board.jsonl missing w1 message\n' >&2; return 1; }
    grep -q 'w2 auto-posted summary' "$board_file" || { printf 'board.jsonl missing w2 auto-post\n' >&2; return 1; }
    printf 'swarm-e2e ok\n'
}

sw_e2e_home=$TEST_WORKDIR/swarm-e2e-home
sw_e2e_repo=$TEST_WORKDIR/swarm-e2e-repo
sw_e2e_mock=$TEST_WORKDIR/mock-swarm-e2e
mkdir -p "$sw_e2e_home" "$sw_e2e_mock" || exit 1
expect_process "T14.3: Swarm end-to-end spawns worktree + inherit workers, wakes, auto-approves, merges, and cleans up" 0 \
    run_swarm_e2e "$sw_e2e_home" "$TEST_BIN_DIR" "$TEST_WORKDIR" "$sw_e2e_repo" "$RUBY" "$MOCK_AGENT" "$sw_e2e_mock" <<'STDOUT' 3<<'STDERR'
swarm-e2e ok
STDOUT
STDERR

# T14.4: Merge strategies (ff, squash, and conflict auto-abort leaving main clean).
run_swarm_merge_strategies() {
    home_dir=$1
    bin_dir=$2
    work_dir=$3
    repo_dir=$4
    ruby_bin=$5
    mock_script=$6
    mock_dir=$7

    init_swarm_repo "$repo_dir" || return 1
    out=$(cd "$repo_dir" && MICROGRAVITY_HOME="$home_dir" MICROGRAVITY_ACP_COMMAND="$ruby_bin" \
        MICROGRAVITY_ACP_ARGS="$mock_script swarm-merge-strategies $mock_dir" \
        PATH="$bin_dir:$PATH" microgravity --swarm --max-workers 4 "Test merge strategies" 2>"$work_dir/swarm-merge.err")
    rc=$?
    [ "$rc" -eq 0 ] || { cat "$work_dir/swarm-merge.err" >&2; return "$rc"; }
    if [ -s "$mock_dir/agent.errors" ]; then cat "$mock_dir/agent.errors" >&2; return 1; fi
    [ "$out" = "Merge strategies verified" ] || { printf 'unexpected stdout: %s\n' "$out" >&2; return 1; }

    grep -qx 'fast-forward ok' "$repo_dir/ff.txt" || { printf 'missing ff.txt\n' >&2; return 1; }
    grep -qx 'part 1' "$repo_dir/squash.txt" || { printf 'missing part 1 in squash.txt\n' >&2; return 1; }
    grep -qx 'part 2' "$repo_dir/squash.txt" || { printf 'missing part 2 in squash.txt\n' >&2; return 1; }
    grep -qx 'from main' "$repo_dir/shared.txt" || { printf 'shared.txt not preserved on main\n' >&2; return 1; }

    # Verify custom squash commit message landed as one commit and main is clean.
    git -C "$repo_dir" log --format=%s | grep -qx 'squashed feature' || {
        printf 'missing squashed feature commit in git log\n' >&2
        return 1
    }
    dirty=$(git -C "$repo_dir" status --porcelain)
    [ -z "$dirty" ] || { printf 'main checkout dirty after conflict abort:\n%s\n' "$dirty" >&2; return 1; }
    wt_count=$(git -C "$repo_dir" worktree list --porcelain | grep -c '^worktree ')
    [ "$wt_count" -eq 1 ] || { printf 'stale worktrees after merge tests: %s\n' "$wt_count" >&2; return 1; }
    printf 'swarm-merge-strategies ok\n'
}

sw_ms_home=$TEST_WORKDIR/swarm-ms-home
sw_ms_repo=$TEST_WORKDIR/swarm-ms-repo
sw_ms_mock=$TEST_WORKDIR/mock-swarm-ms
mkdir -p "$sw_ms_home" "$sw_ms_mock" || exit 1
expect_process "T14.4: swarm_merge supports ff, squash, and conflict auto-abort leaving main clean" 0 \
    run_swarm_merge_strategies "$sw_ms_home" "$TEST_BIN_DIR" "$TEST_WORKDIR" "$sw_ms_repo" "$RUBY" "$MOCK_AGENT" "$sw_ms_mock" <<'STDOUT' 3<<'STDERR'
swarm-merge-strategies ok
STDOUT
STDERR

# T14.5: Interactive TUI Swarm activation (/swarm), Swarm strip, Alt+1/Alt+9/Alt+0, direct worker post, /status, /kill all.
run_swarm_ui() {
    home_dir=$1
    ruby_bin=$2
    mock_script=$3
    mock_dir=$4
    suite_dir=$5
    app_bin=$6
    ui_mode=$7

    env -u MICROGRAVITY_CODEMODE MICROGRAVITY_HOME="$home_dir" \
        MICROGRAVITY_ACP_COMMAND="$ruby_bin" \
        MICROGRAVITY_ACP_ARGS="$mock_script swarm-ui $mock_dir" \
        "$ruby_bin" "$suite_dir/swarm-ui.rb" "$app_bin" "$ui_mode"
    rc=$?
    if [ -s "$mock_dir/agent.errors" ]; then cat "$mock_dir/agent.errors" >&2; return 1; fi
    return "$rc"
}

sw_ui_home=$TEST_WORKDIR/swarm-ui-home
sw_ui_mock=$TEST_WORKDIR/mock-swarm-ui
mkdir -p "$sw_ui_home" "$sw_ui_mock" || exit 1
expect_process "T14.5: interactive TUI renders Swarm strip, worker pane, board view, Alt+0..9, and /kill" 0 \
    run_swarm_ui "$sw_ui_home" "$RUBY" "$MOCK_AGENT" "$sw_ui_mock" "$TEST_DIR" "$APP" slash <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR

# T14.6: Running `microgravity swarm "<prompt>"` on a TTY opens the interactive Swarm TUI automatically.
sw_cli_ui_home=$TEST_WORKDIR/swarm-cli-ui-home
sw_cli_ui_mock=$TEST_WORKDIR/mock-swarm-cli-ui
mkdir -p "$sw_cli_ui_home" "$sw_cli_ui_mock" || exit 1
expect_process "T14.6: microgravity swarm PROMPT opens interactive Swarm TUI on a TTY" 0 \
    run_swarm_ui "$sw_cli_ui_home" "$RUBY" "$MOCK_AGENT" "$sw_cli_ui_mock" "$TEST_DIR" "$APP" cli-prompt <<'STDOUT' 3<<'STDERR'
STDOUT
STDERR
