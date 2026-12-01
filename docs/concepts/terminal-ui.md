# Terminal UI

MicroGravity's interactive terminal UI (`ui.cpp`) uses `termbox2` for 256-color
rendering, mouse-wheel scrolling, and bracketed paste, and `md4c` for live
streaming Markdown rendering.

## Keybindings

| Key | Action |
|---|---|
| `Enter` | Send prompt, run highlighted slash command, or confirm picker / permission choice |
| `Ctrl+J` | Insert a newline in the composer |
| `Esc` / `Ctrl+C` | Cancel active permission/picker modal, interrupt active turn (`session/cancel`), or clear composer |
| `Ctrl+T` | Expand / collapse long tool output blocks |
| `Ctrl+R` | Start a new Antigravity session (when idle) |
| `Ctrl+L` | Redraw screen |
| `Ctrl+A` / `Ctrl+E` | Jump to start / end of line |
| `Alt+Left` / `Alt+Right` (or `Alt+B` / `Alt+F`) | Jump by word |
| `Alt+Backspace` | Delete previous word |
| `Ctrl+U` / `Ctrl+K` | Delete to start / end of composer |
| `PgUp` / `PgDn` / Mouse wheel | Scroll transcript |
| `Ctrl+D` | Quit when composer is empty and idle (otherwise forward-delete) |
| `Ctrl+Q` | Quit immediately (cancelling any active turn cleanly) |

## Slash Commands

| Command | Description |
|---|---|
| `/model [name]` | Switch Antigravity model (opens interactive picker when empty) |
| `/effort [level]` | Switch thinking effort for the current model |
| `/mode [name]` | Switch execution mode (`default`, `auto_edit`, `plan`, `yolo`) |
| `/new` | Close the current ACP session and start a fresh one |
| `/status` | Show backend info, session ID, model, effort, mode, saved turns, and context tokens |
| `/quit` | Exit MicroGravity |

## Interactive Permission & Question Modals

When `agy acp` emits a `session/request_permission` request (either for tool
approval or a native Antigravity `interaction_*` question), the UI opens a
modal overlay directly above the footer. Use `↑` / `↓` to select an option,
`Enter` to confirm, or `Esc` / `Ctrl+C` to cancel.
