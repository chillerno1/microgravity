<p align="center"><strong>MicroGravity</strong> is an ultra-lightweight C++23 terminal frontend and CLI for Google Antigravity.</p>

MicroGravity is derived from [MicroCodex](https://github.com/chillerno1/microcodex) and talks to the official Antigravity CLI over the [Agent Client Protocol](https://agentclientprotocol.com) (`agy acp`). It uses your Antigravity sign-in, quota, and models (Gemini 4 Neon, Gemini 4 Carbon, Gemini 4 Hydrogen, and partner models where available) while keeping MicroCodex's fast single-binary C++23 terminal UI, one-shot prompt mode, local conversation mirror, and JSON-lines `serve` interface.

---

## Prerequisites

- [Antigravity CLI (`agy`)](https://antigravity.google/docs/install) installed and available on `PATH`
- Building from source requires a C++23 compiler (`g++` or `clang++`) and `make` — no libcurl or OpenSSL runtime dependencies are required.

## Install

Install the latest release (Linux x86_64/arm64, macOS Apple Silicon/Intel):

```shell
curl -fsSL https://github.com/chillerno1/microgravity/releases/latest/download/install.sh | sh
```

## Building from source

```shell
git clone --recurse-submodules https://github.com/chillerno1/microgravity.git
cd microgravity
make && make install
```

The stripped binary is written to `build/microgravity` (~650 KiB). Run the test suite with `make test` and footprint checks with `make footprint`.

## Quickstart

Sign in with your Google / Antigravity account (runs `agy acp --login`):

```shell
microgravity login
```

Or authenticate with a Gemini API key by setting `GEMINI_API_KEY`.

Then launch an interactive terminal session or run a one-shot prompt:

```shell
microgravity
microgravity "Find the failing test, fix it, and run the relevant test suite"
```

### Selecting model, thinking effort, and execution mode

List the models and thinking levels available to your Antigravity account:

```shell
microgravity models
```

Override defaults per invocation or via environment variables (`MICROGRAVITY_MODEL`, `MICROGRAVITY_EFFORT`, `MICROGRAVITY_MODE`):

```shell
microgravity --model gemini-4-neon --effort xhigh "Audit the ACP shutdown path"
microgravity --mode auto_edit --sandbox
microgravity --yolo "Run the test suite and summarize failures"
```

Inside the interactive TUI, slash commands let you switch live:

- `/model [name]` — switch Antigravity model (opens interactive picker when no argument is given)
- `/effort [level]` — switch thinking level for the current model
- `/mode [name]` — switch execution mode (`default`, `auto_edit`, `plan`, `yolo`)
- `/new` — start a new Antigravity session
- `/swarm [goal]` — start Swarm mode (with an optional goal) or open the live coordinator/worker/board picker
- `/board` — switch to the shared swarm message board
- `/view [name]` — switch between `coordinator`, `board`, or a named worker transcript
- `/kill [name|all]` — stop a swarm worker (or all active workers)
- `/status` — display backend version, session ID, model, effort, mode, Code Mode, Swarm status, and token usage
- `/quit` — exit MicroGravity

### Permissions and questions

When `agy acp` requests permission to run a command or edit a file (or asks a multiple-choice question), MicroGravity displays an interactive modal picker in the TUI (or prompts on `/dev/tty` in one-shot mode). Pass `--yolo` (or `--dangerously-skip-permissions`) to auto-approve tool requests in non-interactive runs.

### Conversations and `serve` mode

Every session is mirrored as append-only JSONL under `$MICROGRAVITY_HOME/conversations` (default `~/.microgravity/conversations`) so local history is instant offline while `agy acp` owns the live session:

```shell
microgravity list                 # local conversation mirror
microgravity list --remote        # Antigravity ACP session/list
microgravity show <session-id>
microgravity resume <session-id> [PROMPT]
microgravity serve [resume <session-id>]
```

### Built-in Code Mode (multi-edit batched tool execution)

MicroGravity embeds a zero-dependency C++23 stdio MCP server (`microgravity mcp-codemode`) directly inside the same single binary and attaches it to every Antigravity ACP session via `mcpServers`. Instead of burning separate turns for each file read, edit, write, delete, or shell command, Antigravity can batch them into a single `execute` call:

- **Operations**: `read`, `edit` (single, multi-hunk `edits`, `replace_all`, or `glob`), `write`, `rm`, `glob`, `grep`, and `shell`, plus `as`/`files_from` chaining across steps.
- **Zero nested escaping (`blobs`)**: pass raw multiline snippets once in a top-level `blobs` map and reference them with `old_blob`, `new_blob`, or `content_blob`.
- **Atomic staging & rollback**: contiguous `edit`/`write`/`rm` ops stage in memory and commit atomically; if any file op fails, all staged or previously committed changes roll back cleanly.
- **Workspace confinement**: every path is canonicalized and checked against the session's workspace (`--cwd` + `--add-dir`), rejecting `..` and symlink escapes, binary edits, and runaway shell commands.
- **Compact UI**: renders as a grouped `Execute` tree (`✓` / `✗` per op) with collapsed verbose output (`Ctrl+T` to expand) and human-readable batch summaries in the permission picker.

Control Code Mode with `--codemode` or `MICROGRAVITY_CODEMODE`:

```shell
microgravity                          # soft mode (default): eager execute MCP + prompt guidance
microgravity --codemode=strict        # strict mode: also disables built-in edit_file/write_file/run_command
microgravity --no-codemode            # off: plain ACP session with no Code Mode MCP
microgravity mcp-codemode --cwd .     # standalone stdio MCP server usable from any MCP client
```

### Built-in Swarm (lightweight multi-agent orchestration)

MicroGravity also includes a minimal native Swarm engine (`swarm.cpp`, `microgravity mcp-swarm`) inside the same binary. Enable it with `--swarm`, `microgravity swarm [PROMPT]`, or `/swarm [goal]` inside the TUI:

- **Coordinator + async workers**: the coordinator gets six MCP tools (`swarm_spawn`, `swarm_post`, `swarm_read`, `swarm_wait`, `swarm_merge`, `swarm_kill`) over a private `AF_UNIX` socket; each worker runs its own `agy acp` session with Code Mode enabled and auto-approved permissions, plus `swarm_post` and `swarm_read`.
- **Isolated git worktrees + clean merging**: spawn read-only researchers with `workspace: "inherit"` or parallel editors with `workspace: "worktree"` (each gets its own `swarm/<id>/<name>` branch). Land finished branches back into main with `swarm_merge` (`merge`, `ff`, or `squash`, auto-committing clean worker edits and auto-aborting on conflicts so main stays clean).
- **Live TUI strip & panes**: when Swarm is active, a compact 1-row top strip shows `[0] coord`, `[1..8] <worker>` with live spinners/status icons, and `[9] board`. Switch panes with `Alt+0..9` or `/view` / `/board`, and type directly in a worker pane to wake `@<worker>` or in the board pane to broadcast to `@all`.
- **Persistent board log**: every board message is appended to `$MICROGRAVITY_HOME/swarms/<id>/board.jsonl`.

```shell
microgravity swarm "Split into 2 worktree workers to refactor parser and tests"  # opens Swarm TUI on a TTY
microgravity swarm -p "Run headless swarm summary"                              # headless one-shot mode
microgravity --swarm --max-workers 3
```

### Global instructions

Optional extra instructions in `$MICROGRAVITY_HOME/AGENTS.md` (or `AGENTS.override.md`, capped at 32 KiB) are appended via Antigravity ACP's `_meta.antigravity.systemPrompt.append` capability when starting or resuming a session.

## Docs

- [**Architecture**](docs/concepts/architecture.md)
- [**CLI reference**](docs/reference/cli.md)
- [**Terminal UI**](docs/concepts/terminal-ui.md)
- [**Conversation files**](docs/reference/conversation-files.md)
- [**Tests**](tests/TESTS.md)

Licensed under the [Apache-2.0 License](LICENSE). See [NOTICE](NOTICE) for third-party attributions.
