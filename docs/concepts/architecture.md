# Architecture

MicroGravity is a single C++23 executable that acts as an ultra-lightweight
terminal frontend, one-shot runner, and JSON-lines `serve` bridge for the
official Google Antigravity CLI (`agy acp`) using the Agent Client Protocol
(ACP).

The repository stays flat: every `.cpp`/`.h` pair at the root is one module,
and `Makefile` compiles all `*.cpp` files it finds. The only third-party code
lives in `vendor/` as git submodules:
[termbox2](https://github.com/termbox/termbox2) for terminal rendering and
[md4c](https://github.com/mity/md4c) for Markdown parsing. Unlike MicroCodex,
MicroGravity needs neither libcurl nor OpenSSL because all networking,
authentication, and tool execution stay inside `agy acp`.

## Modules

```mermaid
flowchart TB
    subgraph entry["Entry point"]
        main["main.cpp<br/>CLI parsing, subcommands, serve"]
    end
    subgraph frontends["Front ends"]
        ui["ui.cpp<br/>interactive TUI & permission modal"]
        slash["slash-command.cpp<br/>/model /effort /mode /new /status /quit"]
    end
    subgraph core["ACP core"]
        api["api.cpp — GravityApi<br/>session lifecycle, updates, permissions"]
        acp["acp-client.cpp — AcpClient<br/>POSIX subprocess & JSON-RPC 2.0 stdio"]
        events["event-emitter.cpp"]
        conversation["conversation.cpp<br/>local JSONL mirror"]
        items["response-item.cpp"]
        edit["edit.cpp<br/>ACP diff hunks"]
    end
    subgraph infra["Infrastructure"]
        json["json.cpp — zero-dep scanner"]
        render["markdown · styled-text<br/>shell-highlight · termbox"]
    end

    main --> ui & api & conversation & slash
    ui --> api & render & slash
    slash --> api
    api --> acp & events & conversation & items & edit & json
    acp --> json
    conversation & items --> json
```

## Process and Thread Model

- `AcpClient` spawns `agy acp` in its own POSIX process group (`setpgid(0, 0)`)
  with stdin/stdout/stderr pipes.
- A reader thread consumes NDJSON frames from child stdout and routes responses,
  notifications (`session/update`), and incoming agent requests
  (`session/request_permission`).
- Incoming agent requests execute on a dedicated request worker thread so
  interactive permission prompts never stall stdout streaming or
  `session/cancel` delivery.
- A stderr thread retains a bounded 16 KiB tail for diagnostics without ever
  blocking the child's stderr pipe.
- On `shutdown()` or destruction, `AcpClient` closes stdin, waits briefly for
  graceful exit, then terminates the child process group (`SIGTERM`, then
  `SIGKILL`) so no orphaned subprocesses remain.
