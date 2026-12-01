# CLI Reference

## Synopsis

```text
microgravity login
microgravity logout
microgravity models
microgravity list [--remote]
microgravity show ID
microgravity [OPTIONS] resume ID [PROMPT]
microgravity [OPTIONS] serve [resume ID]
microgravity [OPTIONS] swarm [PROMPT]
microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
microgravity mcp-swarm --socket PATH --member NAME
microgravity [OPTIONS]
microgravity [OPTIONS] PROMPT
```

## Subcommands

- `login`: runs `agy acp --login` interactively to sign in with your Google / Antigravity account.
- `logout`: invokes ACP `logout` (with `auth/logout` fallback) on the Antigravity ACP server.
- `models`: lists models and thinking levels available to your account.
- `list`: prints locally mirrored conversations (`ID`, `created_at`, `model`, `working_directory`). Pass `--remote` to query `agy acp`'s `session/list`.
- `show ID`: prints the saved user messages, tool calls, tool outputs, and assistant replies from a local conversation file.
- `resume ID [PROMPT]`: resumes an Antigravity session via ACP `session/resume` (falling back to `session/load`). Restores the saved working directory and model when a local mirror exists, or resumes a remote-only Antigravity session ID directly.
- `serve [resume ID]`: speaks newline-delimited JSON commands on stdin and events on stdout.
- `swarm [PROMPT]`: shorthand for `--swarm`, starting MicroGravity with the built-in Swarm coordinator MCP server enabled. On an interactive TTY, opens the Swarm TUI (immediately running `PROMPT` if provided); pass `-p` / `--print` or redirect stdout for headless one-shot mode.
- `mcp-codemode [--cwd DIR] [--add-dir DIR] [--max-ops N] [--timeout-ms N]`: runs MicroGravity's built-in Code Mode stdio MCP server exposing the batched `execute` tool (spawned automatically by ACP sessions, and also usable standalone).
- `mcp-swarm --socket PATH --member NAME`: thin stdio MCP bridge connecting an ACP session to MicroGravity's in-process `SwarmManager` over its private `AF_UNIX` socket.

## Options

| Flag | Description |
|---|---|
| `--model MODEL` | Select the Antigravity model |
| `--effort EFFORT` | Select the thinking level (`none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`) |
| `--mode MODE` | Select the execution mode (`default`, `auto_edit`, `plan`, `yolo`) |
| `--codemode MODE` | Built-in Code Mode policy: `soft` (default), `strict` (also disables native `edit_file`/`write_file`/`run_command`), or `off` |
| `--no-codemode` | Disable built-in Code Mode (same as `--codemode off`) |
| `--swarm` | Enable built-in Swarm coordinator MCP (`swarm_spawn`, `swarm_post`, `swarm_read`, `swarm_wait`, `swarm_merge`, `swarm_kill`) |
| `--max-workers N` | Maximum concurrent swarm workers (`1`–`8`, default `4`) |
| `--yolo` | Auto-approve ACP tool permission requests |
| `--dangerously-skip-permissions` | Auto-approve permissions and pass `--dangerously-skip-permissions` to `agy acp` |
| `--sandbox` | Pass `--sandbox` to `agy acp` |
| `--add-dir DIR` | Forward an extra workspace directory (repeatable) |
| `--agent NAME` | Forward `--agent NAME` to `agy acp` |
| `--auth-method METHOD` | Explicitly authenticate with `oauth-personal`, `oauth-business`, `gemini-api-key`, or `agent-platform` |

## Environment Variables

- `MICROGRAVITY_HOME`: local data directory (default `~/.microgravity`)
- `MICROGRAVITY_MODEL`: default model when `--model` is omitted
- `MICROGRAVITY_EFFORT`: default thinking level when `--effort` is omitted
- `MICROGRAVITY_MODE`: default execution mode when `--mode` is omitted
- `MICROGRAVITY_CODEMODE`: default Code Mode policy (`soft`, `strict`, `off`; default `soft`)
- `MICROGRAVITY_AUTH_METHOD`: default ACP authentication method
- `MICROGRAVITY_AUTO_APPROVE`: set to `1` or `true` to auto-approve tool permissions
- `MICROGRAVITY_ACP_COMMAND`: override the ACP binary (default `agy`)
- `MICROGRAVITY_ACP_ARGS`: override the whitespace-separated arguments passed to the ACP binary (default `acp`)
- `GEMINI_API_KEY`: automatically triggers `authenticate({"methodId":"gemini-api-key"})` if `session/new` returns `-32000`

## `serve` Protocol

Commands on stdin (one JSON object per line):

- `{"op":"send","text":"..."}`
- `{"op":"interrupt"}`
- `{"op":"permission","request_id":"...","option":"..."}` (or `"cancel":true`)
- `{"op":"set_model","model":"..."}`
- `{"op":"set_effort","effort":"..."}`
- `{"op":"set_mode","mode":"..."}`

Events on stdout: `conversation`, `turn_started`, `thought_delta`, `text_delta`,
`tool_started`, `tool_finished` (with optional `edit` hunks),
`permission_request`, `turn_completed`, `turn_interrupted`, `error`.
