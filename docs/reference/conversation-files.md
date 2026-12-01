# Conversation Files

MicroGravity mirrors each session as an append-only JSON Lines (`.jsonl`) file
under `$MICROGRAVITY_HOME/conversations/<session-id>.jsonl` (default
`~/.microgravity/conversations`). The filename matches the Antigravity ACP
`sessionId`, so `microgravity list`, `microgravity show`, and resumed TUI
scrollback work instantaneously offline while `agy acp` owns the live session.

## Record types

Each line is one complete JSON object terminated by `\n`, written with mode
`0600` and synced with `fsync()`. An unterminated trailing line left by a crash
is truncated away on writable resume.

1. **Metadata** (first line):
   ```json
   {"type":"conversation","version":1,"id":"<session-id>","created_at":"2026-12-01T00:00:00Z","working_directory":"/path","model":"gemini-4-neon"}
   ```
2. **Turn** (`number` strictly consecutive starting at 1):
   ```json
   {"type":"turn","number":1,"id":"<turn-uuid>","items":[...]}
   ```
   Items use compact `message`, `function_call`, and `function_call_output`
   objects for offline display.
3. **Model switch** (written when `/model` or `resume --model` switches models):
   ```json
   {"type":"model","model":"gemini-4-carbon"}
   ```
