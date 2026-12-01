# MicroGravity Tests

Run the full black-box test suite with:

```sh
make test
```

Run a single test file with:

```sh
sh tests/run.sh tests/001-cli.sh
```

Measure binary size and peak RSS against the mock ACP agent with:

```sh
make footprint
```

## How the fixture works

Every test executes the compiled `build/microgravity` binary against
`tests/mock-acp-agent.rb` over real stdin/stdout pipes by setting
`MICROGRAVITY_ACP_COMMAND` and `MICROGRAVITY_ACP_ARGS`. Interactive UI tests
drive the real termbox2 frontend inside a Ruby PTY.

| Suite | Coverage |
|---|---|
| `001-cli.sh` | `--help`, argument validation, unauthenticated prompt, `logout`, `models`, `list --remote` |
| `002-prompt.sh` | Streaming prompt, `--model`/`--effort`/`--mode`, `MICROGRAVITY_EFFORT`, `AGENTS.override.md`, `GEMINI_API_KEY` auth fallback |
| `003-tools-and-permissions.sh` | ACP `tool_call`/`tool_call_update` + diffs, `--yolo` auto-approval, non-interactive deny, interactive TUI permission picker |
| `004-conversation.sh` | Local JSONL persistence, `list`, `show`, `resume` (local and remote-only session IDs) |
| `005-interruption.sh` | Headless `SIGINT` -> `session/cancel`, interactive `Esc` cancel and follow-up turn |
| `006-launcher.sh` | `launcher.sh` and `install.sh` update check, checksum verification, and install layout |
| `007-paste.sh` | Bracketed multiline and large-paste placeholder handling |
| `008-keybindings.sh` | Composer navigation, word jumps, and multiline editing |
| `009-errors.sh` | ACP RPC errors, subprocess crash stderr capture, missing ACP binary |
| `010-invisible-paste.sh` | Invisible/zero-width paste sanitization and atomic placeholder deletion |
| `011-slash-commands.sh` | `/status`, `/effort`, `/model`, `/new`, `/quit`, and persisted model resume |
| `012-serve.sh` | JSON-lines `serve` protocol, permission bridge, edit hunks, and `interrupt` + resume |
| `013-codemode.sh` | Built-in `mcp-codemode` stdio MCP server (`blobs`, atomic staging & rollback, `glob`/`grep`/`as`/`files_from` pipelines, workspace & symlink confinement, shell timeouts), ACP end-to-end injection, `soft`/`strict`/`off` modes, and TUI `Execute` tree rendering |
| `014-swarm.sh` | Built-in Swarm (`mcp-swarm` validation, worktree + inherit worker spawning, auto-approved worker permissions, `--max-workers` cap, `swarm_wait`, `swarm_post` wakeup, auto-post, `swarm_merge` `merge`/`ff`/`squash` + conflict auto-abort, `swarm_kill` worktree cleanup, `board.jsonl`, and TUI Swarm strip / `Alt+0..9` / `/swarm` / `/kill`) |
