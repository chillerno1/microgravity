#!/bin/sh
# shellcheck disable=SC2154

# Plays one serve session. Each step is a command line for stdin, or
# "FILE TEXT", which waits until FILE contains TEXT before the next step.
# UUIDs are normalized to ID for deterministic output comparison.
# shellcheck disable=SC2016
serve_session='
log=$1
shift
for step in "$@"; do
    case $step in
        "{"*) printf "%s\n" "$step" ;;
        *)
            attempt=0
            until grep -q "${step#* }" "${step%% *}" 2>/dev/null; do
                attempt=$((attempt + 1))
                [ "$attempt" -lt 1000 ] || exit 1
                sleep 0.01
            done
            ;;
    esac
done | microgravity serve > "$log"
status=$?
sed -E "s/[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}/ID/g" "$log"
exit "$status"
'

serve_home=$TEST_WORKDIR/serve-home
mkdir -p "$serve_home" || exit 1

log=$TEST_WORKDIR/serve-edit.log
expect_process "T12.1: serve streams thoughts, permission requests, edit diffs and rejects bad commands" 0 \
    run_with_mock serve-edit-and-permission env MICROGRAVITY_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{not json' '{"op":"bogus","id":"a"}' '{"op":"send","text":"Edit the requested file"}' \
        "$log permission_request" '{"op":"permission","request_id":"srv-100","option":"allow-once"}' \
        "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID","model":"gemini-4-neon","effort":"medium","mode":"default"}
{"event":"error","message":"Invalid command: Expected a JSON string"}
{"event":"error","id":"a","message":"Expected {\"op\":\"send\",\"text\":\"...\"} or {\"op\":\"interrupt\"}"}
{"event":"turn_started","turn":"ID"}
{"event":"thought_delta","turn":"ID","text":"Checking edit"}
{"event":"permission_request","request_id":"srv-100","call":"call_edit","title":"Edit file","detail":"{\"path\":\"edit-target.txt\"}","options":[{"id":"allow-once","name":"Allow once","kind":"allow_once"},{"id":"reject-once","name":"Deny","kind":"reject_once"}]}
{"event":"tool_started","turn":"ID","call":"call_edit","tool":"edit","args":"{\"path\":\"edit-target.txt\"}"}
{"event":"tool_finished","turn":"ID","call":"call_edit","tool":"edit","output":"Edited edit-target.txt","ok":true,"edit":{"path":"edit-target.txt","hunks":[{"old_start":2,"new_start":2,"lines":[" line one","-line two","+line two changed"," line three"]}]}}
{"event":"text_delta","turn":"ID","text":"Edited edit-target.txt"}
{"event":"turn_completed","turn":"ID","text":"Edited edit-target.txt"}
STDOUT
STDERR

mock_dir=$TEST_WORKDIR/mock-$((tests_run + 1))
log=$TEST_WORKDIR/serve-interrupt.log
expect_process "T12.2: serve interrupts a turn from stdin and continues the conversation" 0 \
    run_with_mock interrupt-continue env MICROGRAVITY_HOME="$serve_home" PATH="$TEST_BIN_DIR:$PATH" \
        sh -c "$serve_session" serve-session "$log" \
        '{"op":"send","text":"Start interrupt test"}' "$mock_dir/interrupt-ready ready" \
        '{"op":"send","id":7,"text":"too early"}' '{"op":"interrupt"}' "$log turn_interrupted" \
        '{"op":"send","text":"continue"}' "$log turn_completed" <<'STDOUT' 3<<'STDERR'
{"event":"conversation","id":"ID","model":"gemini-4-neon","effort":"medium","mode":"default"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Partial answer"}
{"event":"error","id":7,"message":"A turn is already running"}
{"event":"turn_interrupted","turn":"ID","reason":"Antigravity turn was interrupted"}
{"event":"turn_started","turn":"ID"}
{"event":"text_delta","turn":"ID","text":"Continued partial answer"}
{"event":"turn_completed","turn":"ID","text":"Continued partial answer"}
STDOUT
STDERR
