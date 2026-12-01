#!/bin/sh
# Checks that MicroGravity stays small on disk and in memory. Measures the
# stripped executable and peak RSS against the mock ACP agent.
#
# Usage: sh tests/footprint.sh [--base REV] [--report FILE]

max_binary_bytes=1048576 # 1 MiB: stripped build/microgravity
max_peak_rss_kib=16384   # 16 MiB: peak RSS of one session against the mock ACP agent
max_growth_percent=5

scenarios='default-prompt|Say hello
tool-and-diff|Run tools'
runs=3

usage() {
    printf 'usage: sh tests/footprint.sh [--base REV] [--report FILE]\n' >&2
    exit 2
}

base=
report_file=
while [ "$#" -gt 0 ]; do
    case $1 in
        --base)
            [ "$#" -ge 2 ] || usage
            base=$2
            shift 2
            ;;
        --report)
            [ "$#" -ge 2 ] || usage
            report_file=$2
            shift 2
            ;;
        *) usage ;;
    esac
done

repo=$(cd "$(dirname "$0")/.." && pwd) || exit 1
binary=$repo/build/microgravity
peak_rss=$repo/build/peak-rss
for required in "$binary" "$peak_rss"; do
    if [ ! -x "$required" ]; then
        printf '%s is missing; run "make footprint"\n' "$required" >&2
        exit 1
    fi
done

unset MICROGRAVITY_MODEL MICROGRAVITY_EFFORT MICROGRAVITY_MODE MICROGRAVITY_AUTH_METHOD \
    MICROGRAVITY_ACP_COMMAND MICROGRAVITY_ACP_ARGS MICROGRAVITY_AUTO_APPROVE MICROGRAVITY_CODEMODE

work=$(mktemp -d "${TMPDIR:-/tmp}/microgravity-footprint.XXXXXX") || exit 1
base_tree=
# shellcheck disable=SC2317,SC2329
cleanup() {
    if [ -n "$base_tree" ]; then
        git -C "$repo" worktree remove --force "$base_tree" >/dev/null 2>&1
    fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

measure_peak_rss() {
    measured_binary=$1
    mock_agent=$2
    scenario=$3
    prompt=$4
    largest=0
    run=1
    while [ "$run" -le "$runs" ]; do
        dir=$(mktemp -d "$work/run.XXXXXX") || return 1
        mkdir -p "$dir/home" "$dir/project" "$dir/mock" || return 1

        (cd "$dir/project" &&
            HOME=$dir MICROGRAVITY_HOME=$dir/home \
                MICROGRAVITY_ACP_COMMAND=ruby \
                MICROGRAVITY_ACP_ARGS="$mock_agent $scenario $dir/mock" \
                "$peak_rss" "$dir/peak" "$measured_binary" "$prompt") \
            </dev/null >"$dir/app.out" 2>"$dir/app.err"
        app_status=$?
        if [ "$app_status" -ne 0 ] || [ -s "$dir/mock/agent.errors" ]; then
            printf '%s failed in scenario %s (exit %s):\n' "$measured_binary" "$scenario" "$app_status" >&2
            cat "$dir/app.err" "$dir/mock/agent.errors" 2>/dev/null >&2
            return 1
        fi
        peak=$(cat "$dir/peak") || return 1
        [ "$peak" -gt "$largest" ] && largest=$peak
        run=$((run + 1))
    done
    printf '%s\n' "$largest"
}

build_base() {
    git -C "$repo" worktree add --quiet --detach "$base_tree" "$1" >&2 || return 1
    git -C "$base_tree" submodule --quiet update --init --recursive >&2 || return 1
    if ! make -C "$base_tree" build/microgravity >"$work/base-build.log" 2>&1; then
        cat "$work/base-build.log" >&2
        return 1
    fi
    printf '%s\n' "$base_tree/build/microgravity"
}

# shellcheck disable=SC2317,SC2329
kib() { awk -v value="$1" 'BEGIN { printf "%.1f KiB", value / 1024 }'; }
# shellcheck disable=SC2317,SC2329
mib() { awk -v value="$1" 'BEGIN { printf "%.2f MiB", value / 1024 }'; }

failed=0
rows=
check() {
    label=$1
    format=$2
    budget=$3
    base_value=$4
    current=$5
    result="✅"
    if [ "$current" -gt "$budget" ]; then
        result="❌ over budget"
        failed=1
    fi
    base_shown=–
    change=–
    case $base_value in
        '' | *[!0-9]*) [ -n "$base_value" ] && base_shown=$base_value ;;
        *)
            base_shown=$($format "$base_value")
            change=$(awk -v now="$current" -v was="$base_value" \
                'BEGIN { change = (now - was) * 100 / was
                        if (change > -0.05 && change < 0.05) change = 0
                        printf "%+.1f%%", change }')
            if [ $((current * 100)) -gt $((base_value * (100 + max_growth_percent))) ]; then
                result="❌ grew more than ${max_growth_percent}%"
                failed=1
            fi
            ;;
    esac
    rows="$rows| $label | $($format "$budget") | $base_shown | $($format "$current") | $change | $result |
"
}

base_binary=
if [ -n "$base" ]; then
    base_commit=$(git -C "$repo" rev-parse --verify --quiet "$base^{commit}") || {
        printf 'unknown base revision: %s\n' "$base" >&2
        exit 1
    }
    printf 'Building base %s...\n' "$base" >&2
    base_tree=$work/base
    base_binary=$(build_base "$base_commit") || exit 1
fi

check "Executable (stripped)" kib "$max_binary_bytes" \
    "$([ -n "$base_binary" ] && wc -c <"$base_binary" | tr -d ' ')" \
    "$(wc -c <"$binary" | tr -d ' ')"

while IFS='|' read -r scenario prompt; do
    printf 'Measuring %s...\n' "$scenario" >&2
    current=$(measure_peak_rss "$binary" "$repo/tests/mock-acp-agent.rb" "$scenario" "$prompt") || exit 1
    base_value=
    if [ -n "$base_binary" ]; then
        if [ -f "$base_tree/tests/mock-acp-agent.rb" ] &&
            base_value=$(measure_peak_rss "$base_binary" "$base_tree/tests/mock-acp-agent.rb" \
                "$scenario" "$prompt" 2>/dev/null); then
            :
        else
            base_value="n/a"
        fi
    fi
    check "Peak RSS: $scenario" mib "$max_peak_rss_kib" "$base_value" "$current"
done <<EOF
$scenarios
EOF

head_commit=$(git -C "$repo" rev-parse --short HEAD 2>/dev/null || printf 'working tree')
if [ -n "$base" ]; then
    compared="\`$head_commit\` compared with base \`$(git -C "$repo" rev-parse --short "$base_commit")\`"
else
    compared="\`$head_commit\`"
fi
if [ "$failed" -eq 0 ]; then
    verdict="Within budget."
else
    verdict="**Footprint check failed.** Shrink the change, or raise the budget and explain why."
fi

report=$(cat <<EOF
## Footprint

$compared on $(uname -sm). Peak RSS is the largest of $runs runs against the mock ACP agent.

| Measure | Budget | Base | This build | Change | Result |
|---|---|---|---|---|---|
$rows
$verdict Budgets and the ${max_growth_percent}% growth limit are set at the top of \`tests/footprint.sh\`.
EOF
)
printf '%s\n' "$report"
if [ -n "$report_file" ]; then
    printf '%s\n' "$report" >"$report_file" || exit 1
fi
exit "$failed"
