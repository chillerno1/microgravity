// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "ui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <expected>
#include <future>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "api.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "json.h"
#include "markdown.h"
#include "response-item.h"
#include "shell-highlight.h"
#include "slash-command.h"
#include "styled-text.h"
#include "swarm.h"
#include "terminal.h"

namespace {

using microgravity::ui::appendSpan;
using microgravity::ui::decodeCodepoint;
using microgravity::ui::highlightShell;
using microgravity::ui::lineWithPrefix;
using microgravity::ui::renderMarkdown;
using microgravity::ui::StyledLine;
using microgravity::ui::StyledSpan;
using microgravity::ui::textWidth;
using microgravity::ui::wrapStyledSpans;
using microgravity::ui::wrapStyledText;

constexpr std::size_t maximum_transcript_bytes = std::size_t{512} * 1024;
constexpr std::size_t maximum_tool_preview_bytes = std::size_t{16} * 1024;
constexpr std::size_t large_paste_character_threshold = 1000;
constexpr std::size_t maximum_collapsed_tool_output_rows = 5;
constexpr int animation_frame_milliseconds = 32;
constexpr int idle_poll_milliseconds = 250;
constexpr int maximum_prompt_rows = 6;
constexpr std::size_t maximum_overlay_rows = 10;

// Codex uses a low-contrast surface for user messages and the composer.
// Indexed colors preserve that look without increasing termbox's per-cell
// attribute size from 16 to 32 bits just for true color.
constexpr uintattr_t surface_background = 236;
constexpr uintattr_t muted_foreground = 245;
constexpr uintattr_t faint_foreground = 240;
constexpr uintattr_t success_foreground = 10;
constexpr uintattr_t error_foreground = 9;
constexpr uintattr_t added_background = 22;
constexpr uintattr_t removed_background = 52;

enum class EntryKind : std::uint8_t {
    User,
    Assistant,
    Tool,
    Error,
    Notice,
};

struct MarkdownRenderCache {
    // Assistant text is append-only, so its byte length is a sufficient
    // revision key. Width changes naturally invalidate resize layout.
    std::vector<StyledLine> lines;
    std::size_t source_size = 0;
    int width = -1;
};

struct UiEntry {
    EntryKind kind;
    std::string turn_id;
    std::string call_id;
    std::string title;
    std::string text;
    std::string output;
    MarkdownRenderCache markdown_cache;
    bool finished = true;
    bool succeeded = true;
    std::shared_ptr<const microgravity::EditResult> edit;
};

struct PermissionPrompt {
    microgravity::PermissionRequest request;
    std::size_t selected = 0;
};

struct WorkerPane {
    std::string name;
    std::deque<UiEntry> transcript;
    std::size_t transcript_bytes = 0;
    std::size_t scroll = 0;
};

struct UiState {
    std::deque<UiEntry> transcript;
    std::vector<WorkerPane> worker_panes;
    std::optional<microgravity::SwarmSnapshot> swarm_snapshot;
    std::string active_view = "coordinator";
    std::size_t board_scroll = 0;
    std::vector<std::pair<std::string, std::string>> pending_pastes;
    std::string input;
    std::string paste;
    std::string status = "Ready";
    std::string active_model;
    std::string active_effort;
    std::string active_mode;
    // Active ACP permission/question prompt. Takes precedence over composer keys.
    std::optional<PermissionPrompt> permission;
    // The open slash-command picker. While it is set it takes the keys.
    std::optional<microgravity::OpenPicker> picker;
    // Selected row of the command menu. The menu's entries are not stored:
    // they are recomputed from `input`, so they always match the composer.
    std::size_t command_selection = 0;
    std::size_t input_cursor = 0;
    std::size_t transcript_bytes = 0;
    std::size_t scroll = 0;
    std::chrono::steady_clock::time_point turn_started_at;
    std::chrono::steady_clock::time_point ui_started_at = std::chrono::steady_clock::now();
    int working_row = -1;
    int swarm_bar_row = -1;
    bool tool_output_expanded = false;
    bool pasting = false;
    bool dirty = true;
    bool quitting = false;
};

class PendingPermission {
public:
    microgravity::PermissionDecision ask(const microgravity::PermissionRequest& request, std::stop_token stop_token) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this, &stop_token] { return cancelled_all_ || !current_ || stop_token.stop_requested(); });
        if (cancelled_all_ || stop_token.stop_requested()) {
            return {.cancelled = true, .option_id = {}};
        }

        current_ = request;
        decision_.reset();
        const std::stop_callback wake(stop_token, [this] { cv_.notify_all(); });
        cv_.wait(lock, [this, &stop_token] {
            return decision_.has_value() || cancelled_all_ || stop_token.stop_requested();
        });

        microgravity::PermissionDecision result =
            decision_ ? std::move(*decision_) : microgravity::PermissionDecision{.cancelled = true, .option_id = {}};
        current_.reset();
        decision_.reset();
        cv_.notify_all();
        return result;
    }

    [[nodiscard]] std::optional<microgravity::PermissionRequest> active() const {
        const std::lock_guard lock(mutex_);
        return current_;
    }

    void resolve(microgravity::PermissionDecision decision) {
        {
            const std::lock_guard lock(mutex_);
            if (!current_) return;
            decision_ = std::move(decision);
        }
        cv_.notify_all();
    }

    void cancelAll() {
        {
            const std::lock_guard lock(mutex_);
            cancelled_all_ = true;
            if (current_ && !decision_) {
                decision_ = microgravity::PermissionDecision{.cancelled = true, .option_id = {}};
            }
        }
        cv_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<microgravity::PermissionRequest> current_;
    std::optional<microgravity::PermissionDecision> decision_;
    bool cancelled_all_ = false;
};

class PendingEvents {
public:
    void push(const microgravity::GravityEvent& event) noexcept {
        try {
            std::string text;
            if (event.type != microgravity::GravityEventType::TurnCompleted) {
                const bool is_tool_event = event.type == microgravity::GravityEventType::ToolStarted ||
                                           event.type == microgravity::GravityEventType::ToolFinished;
                const std::size_t length =
                    is_tool_event ? std::min(event.text.size(), maximum_tool_preview_bytes) : event.text.size();
                text.assign(event.text, 0, length);
                if (length != event.text.size()) {
                    text += "\n[output truncated in UI]";
                }
            }

            microgravity::GravityEvent copy{
                .type = event.type,
                .turn_id = event.turn_id,
                .call_id = event.call_id,
                .tool_name = event.tool_name,
                .text = std::move(text),
                .edit = event.edit,
                .succeeded = event.succeeded,
            };

            const std::lock_guard lock(mutex_);
            if ((copy.type == microgravity::GravityEventType::TextDelta ||
                 copy.type == microgravity::GravityEventType::ThoughtDelta) &&
                !events_.empty() && events_.back().type == copy.type && events_.back().turn_id == copy.turn_id) {
                events_.back().text += copy.text;
                return;
            }
            events_.push_back(std::move(copy));
        } catch (...) {
            dropped_event_.store(true, std::memory_order_relaxed);
        }
    }

    std::vector<microgravity::GravityEvent> take() {
        std::vector<microgravity::GravityEvent> result;
        const std::lock_guard lock(mutex_);
        result.swap(events_);
        return result;
    }

    bool takeDroppedFlag() noexcept { return dropped_event_.exchange(false, std::memory_order_relaxed); }

private:
    std::mutex mutex_;
    std::vector<microgravity::GravityEvent> events_;
    std::atomic<bool> dropped_event_ = false;
};

struct WorkerEventItem {
    std::string worker;
    microgravity::GravityEvent event;
};

class PendingWorkerEvents {
public:
    void push(const std::string_view worker, const microgravity::GravityEvent& event) noexcept {
        try {
            std::string text;
            if (event.type != microgravity::GravityEventType::TurnCompleted) {
                const bool is_tool_event = event.type == microgravity::GravityEventType::ToolStarted ||
                                           event.type == microgravity::GravityEventType::ToolFinished;
                const std::size_t length =
                    is_tool_event ? std::min(event.text.size(), maximum_tool_preview_bytes) : event.text.size();
                text.assign(event.text, 0, length);
                if (length != event.text.size()) {
                    text += "\n[output truncated in UI]";
                }
            }
            microgravity::GravityEvent copy{
                .type = event.type,
                .turn_id = event.turn_id,
                .call_id = event.call_id,
                .tool_name = event.tool_name,
                .text = std::move(text),
                .edit = event.edit,
                .succeeded = event.succeeded,
            };

            const std::lock_guard lock(mutex_);
            if ((copy.type == microgravity::GravityEventType::TextDelta ||
                 copy.type == microgravity::GravityEventType::ThoughtDelta) &&
                !events_.empty() && events_.back().worker == worker && events_.back().event.type == copy.type &&
                events_.back().event.turn_id == copy.turn_id) {
                events_.back().event.text += copy.text;
                return;
            }
            events_.push_back({.worker = std::string(worker), .event = std::move(copy)});
        } catch (...) {
            state_dirty_.store(true, std::memory_order_relaxed);
        }
    }

    void markStateDirty() noexcept { state_dirty_.store(true, std::memory_order_relaxed); }

    bool takeStateDirty() noexcept { return state_dirty_.exchange(false, std::memory_order_relaxed); }

    std::vector<WorkerEventItem> take() {
        std::vector<WorkerEventItem> result;
        const std::lock_guard lock(mutex_);
        result.swap(events_);
        return result;
    }

private:
    std::mutex mutex_;
    std::vector<WorkerEventItem> events_;
    std::atomic<bool> state_dirty_{false};
};

struct SwarmUiRuntime {
    std::unique_ptr<microgravity::SwarmManager> manager;
    PendingWorkerEvents pending_events;
    std::size_t max_workers = 4;
};

struct TerminalGuard {
    TerminalGuard() = default;
    TerminalGuard(const TerminalGuard&) = delete;
    TerminalGuard& operator=(const TerminalGuard&) = delete;
    TerminalGuard(TerminalGuard&&) = delete;
    TerminalGuard& operator=(TerminalGuard&&) = delete;
    ~TerminalGuard() {
        microgravity::terminal::disableBracketedPaste();
        tb_shutdown();
    }
};

struct WrappedText {
    std::vector<std::string> lines;
    std::size_t cursor_line = 0;
    int cursor_column = 0;
};

using TurnResult = std::expected<microgravity::GravityApiResponse, std::string>;
using TurnFuture = std::future<TurnResult>;

std::size_t editBytes(const std::shared_ptr<const microgravity::EditResult>& edit) {
    if (!edit) return 0;
    std::size_t bytes = edit->path.size();
    for (const microgravity::EditHunk& hunk : edit->hunks) {
        if (hunk.context_before) bytes += hunk.context_before->size();
        if (hunk.context_after) bytes += hunk.context_after->size();
        for (const std::string& line : hunk.removed_lines) bytes += line.size();
        for (const std::string& line : hunk.added_lines) bytes += line.size();
    }
    return bytes;
}

std::size_t entryBytes(const UiEntry& entry) {
    return entry.turn_id.size() + entry.call_id.size() + entry.title.size() + entry.text.size() + entry.output.size() +
           editBytes(entry.edit);
}

void trimBuffer(std::deque<UiEntry>& transcript, std::size_t& transcript_bytes) {
    while (transcript_bytes > maximum_transcript_bytes && transcript.size() > 1) {
        transcript_bytes -= entryBytes(transcript.front());
        transcript.pop_front();
    }
}

UiEntry& addBufferEntry(std::deque<UiEntry>& transcript, std::size_t& transcript_bytes, UiEntry entry) {
    transcript_bytes += entryBytes(entry);
    transcript.push_back(std::move(entry));
    trimBuffer(transcript, transcript_bytes);
    return transcript.back();
}

void replaceBufferOutput(std::size_t& transcript_bytes, UiEntry& entry, std::string output) {
    transcript_bytes -= entry.output.size();
    entry.output = std::move(output);
    transcript_bytes += entry.output.size();
}

void replaceBufferEdit(std::size_t& transcript_bytes, UiEntry& entry,
                       std::shared_ptr<const microgravity::EditResult> edit) {
    transcript_bytes -= editBytes(entry.edit);
    entry.edit = std::move(edit);
    transcript_bytes += editBytes(entry.edit);
}

void appendBufferText(std::size_t& transcript_bytes, UiEntry& entry, const std::string_view text) {
    entry.text.append(text);
    transcript_bytes += text.size();
}

UiEntry* findBufferToolEntry(std::deque<UiEntry>& transcript, const std::string_view call_id) {
    for (auto& entry : std::ranges::reverse_view(transcript)) {
        if (entry.kind == EntryKind::Tool && entry.call_id == call_id) {
            return &entry;
        }
    }
    return nullptr;
}

void finishBufferAssistantEntries(std::deque<UiEntry>& transcript, const std::string_view turn_id) {
    for (UiEntry& entry : transcript) {
        if (entry.kind == EntryKind::Assistant && entry.turn_id == turn_id) {
            entry.finished = true;
        }
    }
}

void addBufferMessageOnce(std::deque<UiEntry>& transcript, std::size_t& transcript_bytes, const EntryKind kind,
                          const std::string_view text) {
    if (!transcript.empty() && transcript.back().text == text) return;
    addBufferEntry(transcript, transcript_bytes,
                   {
                       .kind = kind,
                       .turn_id = {},
                       .call_id = {},
                       .title = kind == EntryKind::Error ? "error" : "notice",
                       .text = std::string(text),
                       .output = {},
                       .markdown_cache = {},
                       .edit = {},
                   });
}

void applyEventToBuffer(std::deque<UiEntry>& transcript, std::size_t& transcript_bytes,
                        const microgravity::GravityEvent& event, const std::string_view assistant_title) {
    using microgravity::GravityEventType;

    switch (event.type) {
        case GravityEventType::TurnStarted:
        case GravityEventType::ThoughtDelta: break;

        case GravityEventType::TextDelta:
            if (!transcript.empty() && transcript.back().kind == EntryKind::Assistant &&
                transcript.back().turn_id == event.turn_id && !transcript.back().finished) {
                appendBufferText(transcript_bytes, transcript.back(), event.text);
            } else {
                addBufferEntry(transcript, transcript_bytes,
                               {
                                   .kind = EntryKind::Assistant,
                                   .turn_id = event.turn_id,
                                   .call_id = {},
                                   .title = std::string(assistant_title),
                                   .text = event.text,
                                   .output = {},
                                   .markdown_cache = {},
                                   .finished = false,
                                   .edit = {},
                               });
            }
            break;

        case GravityEventType::ToolStarted:
            addBufferEntry(transcript, transcript_bytes,
                           {
                               .kind = EntryKind::Tool,
                               .turn_id = event.turn_id,
                               .call_id = event.call_id,
                               .title = event.tool_name,
                               .text = event.text,
                               .output = {},
                               .markdown_cache = {},
                               .finished = false,
                               .edit = {},
                           });
            break;

        case GravityEventType::ToolFinished: {
            UiEntry* entry = findBufferToolEntry(transcript, event.call_id);
            if (entry == nullptr) {
                entry = &addBufferEntry(transcript, transcript_bytes,
                                        {
                                            .kind = EntryKind::Tool,
                                            .turn_id = event.turn_id,
                                            .call_id = event.call_id,
                                            .title = event.tool_name,
                                            .text = {},
                                            .output = {},
                                            .markdown_cache = {},
                                            .finished = false,
                                            .edit = {},
                                        });
            }
            replaceBufferOutput(transcript_bytes, *entry, event.text);
            replaceBufferEdit(transcript_bytes, *entry, event.edit);
            entry->finished = true;
            entry->succeeded = event.succeeded;
            break;
        }

        case GravityEventType::TurnCompleted: finishBufferAssistantEntries(transcript, event.turn_id); break;

        case GravityEventType::TurnInterrupted:
            finishBufferAssistantEntries(transcript, event.turn_id);
            addBufferMessageOnce(transcript, transcript_bytes, EntryKind::Notice, event.text);
            break;

        case GravityEventType::Error:
            finishBufferAssistantEntries(transcript, event.turn_id);
            addBufferMessageOnce(transcript, transcript_bytes, EntryKind::Error, event.text);
            break;
    }

    trimBuffer(transcript, transcript_bytes);
}

UiEntry& addEntry(UiState& state, UiEntry entry) {
    return addBufferEntry(state.transcript, state.transcript_bytes, std::move(entry));
}

void replaceEntryOutput(UiState& state, UiEntry& entry, std::string output) {
    replaceBufferOutput(state.transcript_bytes, entry, std::move(output));
}

UiEntry* findToolEntry(UiState& state, const std::string_view call_id) {
    return findBufferToolEntry(state.transcript, call_id);
}

WorkerPane& findOrCreateWorkerPane(UiState& state, const std::string_view name) {
    for (WorkerPane& pane : state.worker_panes) {
        if (pane.name == name) return pane;
    }
    state.worker_panes.push_back({.name = std::string(name)});
    return state.worker_panes.back();
}

WorkerPane* findWorkerPane(UiState& state, const std::string_view name) {
    for (WorkerPane& pane : state.worker_panes) {
        if (pane.name == name) return &pane;
    }
    return nullptr;
}

std::size_t& activeScroll(UiState& state) {
    if (state.active_view == "board") return state.board_scroll;
    if (state.active_view != "coordinator") {
        if (WorkerPane* pane = findWorkerPane(state, state.active_view)) return pane->scroll;
    }
    return state.scroll;
}

std::size_t activeScrollValue(const UiState& state) {
    if (state.active_view == "board") return state.board_scroll;
    if (state.active_view != "coordinator") {
        for (const WorkerPane& pane : state.worker_panes) {
            if (pane.name == state.active_view) return pane.scroll;
        }
    }
    return state.scroll;
}

bool anyWorkerWorking(const UiState& state) {
    if (!state.swarm_snapshot) return false;
    return std::ranges::any_of(state.swarm_snapshot->workers, [](const microgravity::SwarmWorkerSnapshot& worker) {
        return worker.state == microgravity::SwarmWorkerState::Working;
    });
}

std::expected<void, std::string> addSavedItem(UiState& state, const microgravity::SavedTurn& turn,
                                              const std::string& item) {
    auto message = microgravity::responseMessage(item);
    if (!message) return std::unexpected(message.error());
    if (auto& value = *message; value) {
        const bool user = value->role == "user";
        addEntry(state, {
                            .kind = user ? EntryKind::User : EntryKind::Assistant,
                            .turn_id = turn.id,
                            .call_id = {},
                            .title = user ? "you" : "antigravity",
                            .text = std::move(value->text),
                            .output = {},
                            .markdown_cache = {},
                            .edit = {},
                        });
        return {};
    }

    auto call = microgravity::responseToolCall(item);
    if (!call) return std::unexpected(call.error());
    if (auto& value = *call; value) {
        addEntry(state, {
                            .kind = EntryKind::Tool,
                            .turn_id = turn.id,
                            .call_id = std::move(value->call_id),
                            .title = std::move(value->name),
                            .text = std::move(value->arguments),
                            .output = {},
                            .markdown_cache = {},
                            .finished = false,
                            .edit = {},
                        });
        return {};
    }

    auto output = microgravity::responseToolOutput(item);
    if (!output) return std::unexpected(output.error());
    if (auto& value = *output; value) {
        UiEntry* entry = findToolEntry(state, value->call_id);
        if (entry != nullptr) {
            replaceEntryOutput(state, *entry, std::move(value->output));
            entry->finished = true;
            entry->succeeded = !entry->output.starts_with("Error:");
        }
    }
    return {};
}

std::expected<void, std::string> loadSavedHistory(UiState& state, microgravity::GravityApi& api) {
    auto initialized = api.initializeConversation();
    if (!initialized) return std::unexpected(initialized.error());

    auto turns = api.readHistoryBefore(api.savedTurnCount(), maximum_transcript_bytes);
    if (!turns) return std::unexpected(turns.error());
    for (const microgravity::SavedTurn& turn : *turns) {
        for (const std::string& item : turn.items) {
            auto added = addSavedItem(state, turn, item);
            if (!added) return added;
        }
    }
    state.scroll = 0;
    state.dirty = true;
    return {};
}

void syncFooterStatus(UiState& state, const microgravity::GravityApi& api) {
    if (auto status = api.status()) {
        state.active_model = std::move(status->model);
        state.active_effort = std::move(status->reasoning_effort);
        state.active_mode = std::move(status->mode);
    }
}

void addMessage(UiState& state, const EntryKind kind, const std::string_view text) {
    addEntry(state, {
                        .kind = kind,
                        .turn_id = {},
                        .call_id = {},
                        .title = kind == EntryKind::Error ? "error" : "notice",
                        .text = std::string(text),
                        .output = {},
                        .markdown_cache = {},
                        .edit = {},
                    });
}

void addNoticeOnce(UiState& state, const EntryKind kind, const std::string_view text) {
    addBufferMessageOnce(state.transcript, state.transcript_bytes, kind, text);
}

void applyEvent(UiState& state, const microgravity::GravityEvent& event) {
    using microgravity::GravityEventType;

    applyEventToBuffer(state.transcript, state.transcript_bytes, event, "antigravity");
    switch (event.type) {
        case GravityEventType::TurnStarted:
            state.status = "Thinking...";
            state.turn_started_at = std::chrono::steady_clock::now();
            break;
        case GravityEventType::ThoughtDelta: state.status = "Thinking..."; break;
        case GravityEventType::ToolStarted: state.status = "Running " + event.tool_name + "..."; break;
        case GravityEventType::ToolFinished: state.status = event.succeeded ? "Tool completed" : "Tool failed"; break;
        case GravityEventType::TurnCompleted: state.status = "Ready"; break;
        case GravityEventType::TurnInterrupted: state.status = "Turn interrupted"; break;
        case GravityEventType::Error: state.status = "Turn failed"; break;
        case GravityEventType::TextDelta: break;
    }

    state.dirty = true;
}

void applyPendingEvents(UiState& state, PendingEvents& pending) {
    for (const microgravity::GravityEvent& event : pending.take()) {
        applyEvent(state, event);
    }
    if (pending.takeDroppedFlag()) {
        state.status = "A display update was dropped (out of memory)";
        state.dirty = true;
    }
}

void applyPendingSwarmUpdates(UiState& state, SwarmUiRuntime& swarm_ui) {
    if (!swarm_ui.manager) return;
    bool changed = false;
    for (const WorkerEventItem& item : swarm_ui.pending_events.take()) {
        WorkerPane& pane = findOrCreateWorkerPane(state, item.worker);
        applyEventToBuffer(pane.transcript, pane.transcript_bytes, item.event, item.worker);
        changed = true;
    }
    if (swarm_ui.pending_events.takeStateDirty() || !state.swarm_snapshot) {
        state.swarm_snapshot = swarm_ui.manager->snapshot();
        for (const microgravity::SwarmWorkerSnapshot& worker : state.swarm_snapshot->workers) {
            (void)findOrCreateWorkerPane(state, worker.name);
        }
        changed = true;
    }
    if (changed) state.dirty = true;
}

void syncPermissionPrompt(UiState& state, const PendingPermission& pending_permission) {
    auto active = pending_permission.active();
    if (!active) {
        if (state.permission) {
            state.permission.reset();
            state.dirty = true;
        }
        return;
    }
    if (!state.permission || state.permission->request.request_id != active->request_id) {
        state.permission = PermissionPrompt{.request = std::move(*active), .selected = 0};
        state.status = state.permission->request.is_question ? "Waiting for answer..." : "Waiting for permission...";
        state.dirty = true;
    }
}

std::size_t previousUtf8(const std::string_view text, std::size_t offset) {
    if (offset == 0) {
        return 0;
    }
    --offset;
    while (offset > 0 && (static_cast<unsigned char>(text[offset]) & 0xc0) == 0x80) {
        --offset;
    }
    return offset;
}

std::size_t nextUtf8(const std::string_view text, const std::size_t offset) {
    if (offset >= text.size()) {
        return text.size();
    }
    std::size_t next = offset + 1;
    while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80) {
        ++next;
    }
    return next;
}

bool isWordCodepoint(const std::uint32_t codepoint) {
    return (codepoint >= 'a' && codepoint <= 'z') || (codepoint >= 'A' && codepoint <= 'Z') ||
           (codepoint >= '0' && codepoint <= '9') || codepoint == '_' || codepoint >= 0x80;
}

bool isWordAt(const std::string_view text, const std::size_t offset) {
    return offset < text.size() && isWordCodepoint(decodeCodepoint(text, offset).first);
}

std::size_t previousWord(const std::string_view text, std::size_t offset) {
    while (offset > 0) {
        const std::size_t previous = previousUtf8(text, offset);
        if (isWordAt(text, previous)) {
            break;
        }
        offset = previous;
    }
    while (offset > 0) {
        const std::size_t previous = previousUtf8(text, offset);
        if (!isWordAt(text, previous)) {
            break;
        }
        offset = previous;
    }
    return offset;
}

std::size_t nextWord(const std::string_view text, std::size_t offset) {
    if (isWordAt(text, offset)) {
        while (offset < text.size() && isWordAt(text, offset)) {
            offset = nextUtf8(text, offset);
        }
        return offset;
    }
    while (offset < text.size() && !isWordAt(text, offset)) {
        offset = nextUtf8(text, offset);
    }
    while (offset < text.size() && isWordAt(text, offset)) {
        offset = nextUtf8(text, offset);
    }
    return offset;
}

std::size_t lineStart(const std::string_view text, const std::size_t offset) {
    if (offset == 0) {
        return 0;
    }
    const std::size_t newline = text.rfind('\n', offset - 1);
    return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t lineEnd(const std::string_view text, const std::size_t offset) {
    const std::size_t newline = text.find('\n', offset);
    return newline == std::string_view::npos ? text.size() : newline;
}

int visualColumn(const std::string_view text, const std::size_t start, const std::size_t end) {
    int column = 0;
    for (std::size_t offset = start; offset < end;) {
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            break;
        }
        if (codepoint == '\t') {
            column += 4 - (column % 4);
        } else if (codepoint != '\r' && codepoint != '\n') {
            column += std::max(0, tb_wcwidth(codepoint));
        }
        offset += length;
    }
    return column;
}

std::size_t offsetAtVisualColumn(const std::string_view text, const std::size_t start, const std::size_t end,
                                 const int target_column) {
    int column = 0;
    std::size_t offset = start;
    while (offset < end) {
        const auto [codepoint, length] = decodeCodepoint(text, offset);
        if (length == 0) {
            break;
        }
        int width = 0;
        if (codepoint == '\t') {
            width = 4 - (column % 4);
        } else if (codepoint != '\r' && codepoint != '\n') {
            width = std::max(0, tb_wcwidth(codepoint));
        }
        if (column + width > target_column) {
            break;
        }
        column += width;
        offset += length;
    }
    return offset;
}

enum class VerticalDirection : std::uint8_t {
    Up,
    Down,
};

std::size_t moveCursorVertically(const std::string_view text, const std::size_t cursor,
                                 const VerticalDirection direction) {
    const std::size_t current_start = lineStart(text, cursor);
    const std::size_t current_end = lineEnd(text, cursor);
    const int column = visualColumn(text, current_start, cursor);

    if (direction == VerticalDirection::Up) {
        if (current_start == 0) {
            return cursor;
        }
        const std::size_t previous_end = current_start - 1;
        const std::size_t previous_start = lineStart(text, previous_end);
        return offsetAtVisualColumn(text, previous_start, previous_end, column);
    }
    if (current_end == text.size()) {
        return cursor;
    }
    const std::size_t next_start = current_end + 1;
    const std::size_t next_end = lineEnd(text, next_start);
    return offsetAtVisualColumn(text, next_start, next_end, column);
}

void keepCursorOutsidePaste(UiState& state) {
    for (const auto& [placeholder, paste] : state.pending_pastes) {
        const auto position = state.input.find(placeholder);
        if (position != std::string::npos && state.input_cursor > position &&
            state.input_cursor < position + placeholder.size()) {
            state.input_cursor = position + placeholder.size();
        }
    }
}

void eraseInputRange(UiState& state, std::size_t first, std::size_t last) {
    if (first == last) return;
    // A placeholder is one editable unit, including for word and line erases.
    bool expanded = true;
    while (expanded) {
        expanded = false;
        for (const auto& [placeholder, paste] : state.pending_pastes) {
            const auto position = state.input.find(placeholder);
            if (position != std::string::npos && first < position + placeholder.size() && last > position &&
                (first > position || last < position + placeholder.size())) {
                first = std::min(first, position);
                last = std::max(last, position + placeholder.size());
                expanded = true;
            }
        }
    }
    std::erase_if(state.pending_pastes, [&](const auto& entry) {
        const auto position = state.input.find(entry.first);
        return position != std::string::npos && first < position + entry.first.size() && last > position;
    });
    state.input.erase(first, last - first);
    state.input_cursor = first;
    state.dirty = true;
}

void insertCodepoint(UiState& state, const std::uint32_t codepoint) {
    std::array<char, 7> utf8{};
    const int length = tb_utf8_unicode_to_char(utf8.data(), codepoint);
    if (length <= 0) {
        return;
    }
    keepCursorOutsidePaste(state);
    state.input.insert(state.input_cursor, utf8.data(), static_cast<std::size_t>(length));
    state.input_cursor += static_cast<std::size_t>(length);
    state.dirty = true;
}

bool isInvisiblePasteCodepoint(const std::uint32_t codepoint) {
    // Keep pasted control and format characters out of termbox's display
    // buffer. They remain in the pending paste and are restored on send.
    if ((codepoint < 0x20 && codepoint != '\r' && codepoint != '\n' && codepoint != '\t') ||
        (codepoint >= 0x7f && codepoint <= 0x9f)) {
        return true;
    }
    return codepoint == 0x00ad || codepoint == 0x061c || (codepoint >= 0x200b && codepoint <= 0x200f) ||
           (codepoint >= 0x202a && codepoint <= 0x202e) || (codepoint >= 0x2060 && codepoint <= 0x206f) ||
           codepoint == 0xfeff;
}

bool pasteNeedsSafeDisplay(const std::string_view paste) {
    for (std::size_t offset = 0; offset < paste.size();) {
        const auto [codepoint, length] = decodeCodepoint(paste, offset);
        if (length == 0) {
            return true;
        }
        if (isInvisiblePasteCodepoint(codepoint)) {
            return true;
        }
        offset += length;
    }
    return false;
}

void insertPaste(UiState& state) {
    for (std::size_t position = state.paste.find('\r'); position != std::string::npos;
         position = state.paste.find('\r', position)) {
        if (position + 1 < state.paste.size() && state.paste[position + 1] == '\n') {
            state.paste.erase(position, 1);
        } else {
            state.paste[position++] = '\n';
        }
    }
    const auto character_count = static_cast<std::size_t>(
        std::ranges::count_if(state.paste, [](const unsigned char byte) { return (byte & 0xc0) != 0x80; }));
    std::string displayed;
    if (character_count > large_paste_character_threshold || pasteNeedsSafeDisplay(state.paste)) {
        const std::string base = "[Pasted Content " + std::to_string(character_count) + " chars]";
        displayed = base;
        for (std::size_t number = 2; state.input.contains(displayed); ++number) {
            displayed = base + " #" + std::to_string(number);
        }
        state.pending_pastes.emplace_back(displayed, std::move(state.paste));
    } else {
        displayed = std::move(state.paste);
    }
    keepCursorOutsidePaste(state);
    state.input.insert(state.input_cursor, displayed);
    state.input_cursor += displayed.size();
    state.paste.clear();
    state.dirty = true;
}

// Tab stops are every four columns.
constexpr int tab_width = 4;

// Wraps composer text into terminal rows and records the row and column of
// the cursor. Each row starts from a prefix, and wrapping happens only once a
// row holds content beyond that prefix.
class TextWrapper {
public:
    TextWrapper(const std::string_view first_prefix, const int width, const std::string_view continuation_prefix)
        : width_(width),
          continuation_prefix_(continuation_prefix),
          line_(first_prefix),
          column_(textWidth(first_prefix)),
          content_start_(column_) {}

    WrappedText wrap(const std::string_view text, const std::size_t cursor) && {
        for (std::size_t offset = 0; offset < text.size();) {
            if (cursor == offset) {
                recordCursor();
            }

            auto [codepoint, length] = decodeCodepoint(text, offset);
            if (length == 0) {
                break;
            }
            appendCodepoint(codepoint, cursor == offset);
            offset += length;
        }

        if (cursor == text.size()) {
            recordCursor();
        }
        result_.lines.push_back(std::move(line_));
        return std::move(result_);
    }

private:
    void recordCursor() {
        if (!cursor_recorded_) {
            result_.cursor_line = result_.lines.size();
            result_.cursor_column = std::min(column_, std::max(0, width_ - 1));
            cursor_recorded_ = true;
        }
    }

    void startContinuation() {
        result_.lines.push_back(std::move(line_));
        line_.assign(continuation_prefix_);
        column_ = textWidth(continuation_prefix_);
        content_start_ = column_;
    }

    void appendTab() {
        const int spaces = tab_width - (column_ % tab_width);
        for (int index = 0; index < spaces; ++index) {
            if (column_ >= width_ && column_ > content_start_) {
                startContinuation();
            }
            line_ += ' ';
            ++column_;
        }
    }

    void appendCodepoint(std::uint32_t codepoint, const bool cursor_before) {
        if (codepoint == '\r') {
            return;
        }
        if (codepoint == '\n') {
            startContinuation();
            return;
        }
        if (codepoint == '\t') {
            appendTab();
            return;
        }

        int codepoint_width = tb_wcwidth(codepoint);
        if (codepoint_width < 0) {
            codepoint = 0xfffd;
            codepoint_width = 1;
        }
        if (codepoint_width > 0 && column_ + codepoint_width > width_ && column_ > content_start_) {
            startContinuation();
            if (cursor_before) {
                // A cursor before the character belongs on the wrapped
                // line, not beyond the right edge of the previous one.
                cursor_recorded_ = false;
                recordCursor();
            }
        }

        std::array<char, 7> utf8{};
        const int encoded = tb_utf8_unicode_to_char(utf8.data(), codepoint);
        if (encoded > 0) {
            line_.append(utf8.data(), static_cast<std::size_t>(encoded));
        }
        column_ += std::max(0, codepoint_width);
    }

    int width_;
    std::string_view continuation_prefix_;
    WrappedText result_;
    std::string line_;
    int column_ = 0;
    int content_start_ = 0;
    bool cursor_recorded_ = false;
};

WrappedText wrapText(const std::string_view text, const int width, const std::string_view first_prefix,
                     const std::string_view continuation_prefix, const std::size_t cursor = std::string_view::npos) {
    return TextWrapper(first_prefix, width, continuation_prefix).wrap(text, cursor);
}

void appendLines(std::vector<StyledLine>& destination, std::vector<StyledLine> source) {
    for (StyledLine& line : source) {
        destination.push_back(std::move(line));
    }
}

std::vector<StyledLine> collapseToolOutput(std::vector<StyledLine> output_lines) {
    if (output_lines.size() <= maximum_collapsed_tool_output_rows) {
        return output_lines;
    }

    const std::size_t visible_rows = maximum_collapsed_tool_output_rows - 1;
    const std::size_t head_rows = visible_rows / 2;
    const std::size_t tail_rows = visible_rows - head_rows;
    const std::size_t omitted_rows = output_lines.size() - head_rows - tail_rows;

    std::vector<StyledLine> collapsed;
    collapsed.reserve(maximum_collapsed_tool_output_rows);
    for (std::size_t index = 0; index < head_rows; ++index) {
        collapsed.push_back(std::move(output_lines[index]));
    }

    StyledLine omission = lineWithPrefix({{.text = "    ", .foreground = faint_foreground}});
    appendSpan(omission, "… +" + std::to_string(omitted_rows) + " lines (ctrl + t to view full output)",
               muted_foreground | TB_DIM);
    collapsed.push_back(std::move(omission));

    for (std::size_t index = output_lines.size() - tail_rows; index < output_lines.size(); ++index) {
        collapsed.push_back(std::move(output_lines[index]));
    }
    return collapsed;
}

std::string toolInvocation(const UiEntry& entry) {
    if (entry.text.empty()) {
        return entry.title;
    }
    return entry.title + '(' + entry.text + ')';
}

std::optional<std::string> bashCommand(const UiEntry& entry) {
    if (entry.title != "bash") {
        return std::nullopt;
    }
    auto command = microgravity::json::nullableJsonStringMember(entry.text, "command");
    if (!command || !*command || (*command)->empty()) {
        return std::nullopt;
    }
    return std::move(*command);
}

// One line of an edit diff: ' ' for context, '-' for removed, '+' for added.
struct DiffLine {
    std::string_view text;
    std::size_t number;
    char marker;
};

struct DiffColors {
    uintattr_t foreground = TB_DEFAULT;
    uintattr_t background = TB_DEFAULT;
};

DiffColors diffColors(const char marker) {
    if (marker == '+') return {.foreground = success_foreground, .background = added_background};
    if (marker == '-') return {.foreground = error_foreground, .background = removed_background};
    return {};
}

void appendDiffLine(std::vector<StyledLine>& lines, const std::size_t number_width, const DiffLine& line,
                    const int width) {
    const bool changed = line.marker == '+' || line.marker == '-';
    const DiffColors colors = diffColors(line.marker);
    std::string number = std::to_string(line.number);
    number.insert(0, number_width - number.size(), ' ');
    const StyledLine first = lineWithPrefix(
        {
            {.text = "    ", .foreground = TB_DEFAULT},
            {.text = number + " ", .foreground = muted_foreground | TB_DIM},
            {.text = std::string(1, line.marker), .foreground = colors.foreground},
        },
        colors.background, changed);
    const StyledLine continuation = lineWithPrefix(
        {
            {.text = std::string(4 + number_width + 2, ' '), .foreground = TB_DEFAULT},
        },
        colors.background, changed);
    appendLines(lines, wrapStyledText(line.text, width, first, continuation, colors.foreground));
}

void appendEditLines(std::vector<StyledLine>& lines, const microgravity::EditResult& edit, const int width) {
    std::size_t added = 0;
    std::size_t removed = 0;
    std::size_t maximum_line = 1;
    for (const microgravity::EditHunk& hunk : edit.hunks) {
        added += hunk.added_lines.size();
        removed += hunk.removed_lines.size();
        if (!hunk.removed_lines.empty()) {
            maximum_line = std::max(maximum_line, hunk.old_start + hunk.removed_lines.size() - 1);
        }
        if (!hunk.added_lines.empty()) {
            maximum_line = std::max(maximum_line, hunk.new_start + hunk.added_lines.size() - 1);
        }
        if (hunk.context_after) {
            maximum_line = std::max(maximum_line, hunk.new_start + hunk.added_lines.size());
        }
    }
    const std::size_t number_width = std::to_string(maximum_line).size();

    StyledLine header;
    appendSpan(header, "• ", muted_foreground | TB_DIM);
    appendSpan(header, "Edited ", TB_DEFAULT | TB_BOLD);
    appendSpan(header, edit.path);
    appendSpan(header, " (");
    appendSpan(header, "+" + std::to_string(added), success_foreground);
    appendSpan(header, " ");
    appendSpan(header, "-" + std::to_string(removed), error_foreground);
    appendSpan(header, ")");
    appendLines(lines, wrapStyledSpans(header.spans, width, StyledLine{},
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}})));

    for (std::size_t hunk_index = 0; hunk_index < edit.hunks.size(); ++hunk_index) {
        const microgravity::EditHunk& hunk = edit.hunks[hunk_index];
        if (hunk_index != 0) {
            StyledLine separator;
            appendSpan(separator, std::string(5 + number_width, ' '));
            appendSpan(separator, "⋮", muted_foreground | TB_DIM);
            lines.push_back(std::move(separator));
        }
        if (hunk.context_before) {
            appendDiffLine(lines, number_width,
                           {.text = *hunk.context_before, .number = hunk.new_start - 1, .marker = ' '}, width);
        }
        for (std::size_t index = 0; index < hunk.removed_lines.size(); ++index) {
            appendDiffLine(lines, number_width,
                           {.text = hunk.removed_lines[index], .number = hunk.old_start + index, .marker = '-'}, width);
        }
        for (std::size_t index = 0; index < hunk.added_lines.size(); ++index) {
            appendDiffLine(lines, number_width,
                           {.text = hunk.added_lines[index], .number = hunk.new_start + index, .marker = '+'}, width);
        }
        if (hunk.context_after) {
            appendDiffLine(
                lines, number_width,
                {.text = *hunk.context_after, .number = hunk.new_start + hunk.added_lines.size(), .marker = ' '},
                width);
        }
    }
}

uintattr_t toolBulletColor(const UiEntry& entry) {
    if (!entry.finished) return muted_foreground;
    return entry.succeeded ? success_foreground : error_foreground;
}

std::string_view toolVerb(const UiEntry& entry, const bool is_command) {
    if (!entry.finished) return "Running ";
    return is_command ? "Ran " : "Called ";
}

void appendCodeModeLines(std::vector<StyledLine>& lines, const UiEntry& entry, const int width,
                         const bool show_full_output) {
    const uintattr_t bullet_color = toolBulletColor(entry);
    StyledLine header;
    appendSpan(header, "• ", static_cast<uintattr_t>(bullet_color | TB_BOLD));
    appendSpan(header, entry.finished ? "Execute" : "Running Execute", TB_DEFAULT | TB_BOLD);
    if (!entry.text.empty()) {
        appendSpan(header, " (" + entry.text + ")", muted_foreground | TB_DIM);
    }
    const StyledLine header_cont = lineWithPrefix({{.text = "  │ ", .foreground = faint_foreground}});
    appendLines(lines, wrapStyledSpans(header.spans, width, StyledLine{}, header_cont));

    if (!entry.finished) return;
    if (entry.output.empty()) {
        StyledLine empty_row = lineWithPrefix({{.text = "  └ ", .foreground = faint_foreground}});
        appendSpan(empty_row, "(no output)", muted_foreground | TB_DIM);
        lines.push_back(std::move(empty_row));
        return;
    }

    // Separate leading trace rows (`✓ `, `✗ `, `↺ `) from optional verbose output sections.
    std::vector<std::string_view> trace_rows;
    std::size_t detail_offset = entry.output.size();
    for (std::size_t pos = 0; pos < entry.output.size();) {
        const std::size_t nl = entry.output.find('\n', pos);
        const std::size_t end = nl == std::string::npos ? entry.output.size() : nl;
        const std::string_view line = std::string_view(entry.output).substr(pos, end - pos);
        if (line.starts_with("✓ ") || line.starts_with("✗ ") || line.starts_with("↺ ")) {
            trace_rows.push_back(line);
            pos = nl == std::string::npos ? entry.output.size() : nl + 1;
            continue;
        }
        if (line.empty() && !trace_rows.empty()) {
            detail_offset = nl == std::string::npos ? entry.output.size() : nl + 1;
            break;
        }
        detail_offset = pos;
        break;
    }

    const std::string_view detail =
        detail_offset < entry.output.size() ? std::string_view(entry.output).substr(detail_offset) : std::string_view();
    const bool has_detail = !detail.empty();

    constexpr std::size_t max_collapsed_trace = 8;
    const bool collapse_trace = !show_full_output && trace_rows.size() > max_collapsed_trace;

    const auto emit_trace_row = [&](const std::string_view row, const bool is_last) {
        std::string_view glyph;
        std::string_view rest = row;
        uintattr_t glyph_color = muted_foreground;
        uintattr_t text_color = TB_DEFAULT;
        if (row.starts_with("✓ ")) {
            glyph = "✓ ";
            rest = row.substr(std::string_view("✓ ").size());
            glyph_color = success_foreground;
        } else if (row.starts_with("✗ ")) {
            glyph = "✗ ";
            rest = row.substr(std::string_view("✗ ").size());
            glyph_color = error_foreground;
            text_color = error_foreground;
        } else if (row.starts_with("↺ ")) {
            glyph = "↺ ";
            rest = row.substr(std::string_view("↺ ").size());
            glyph_color = muted_foreground;
            text_color = muted_foreground;
        }
        const StyledLine first = lineWithPrefix({
            {.text = is_last ? "  └ " : "  ├ ", .foreground = faint_foreground},
            {.text = std::string(glyph), .foreground = glyph_color},
        });
        const StyledLine cont =
            lineWithPrefix({{.text = is_last ? "      " : "  │   ", .foreground = faint_foreground}});
        appendLines(lines, wrapStyledText(rest, width, first, cont, text_color));
    };

    if (collapse_trace) {
        for (std::size_t idx = 0; idx < 6; ++idx) {
            emit_trace_row(trace_rows[idx], false);
        }
        StyledLine omitted = lineWithPrefix({{.text = "  ├ ", .foreground = faint_foreground}});
        appendSpan(omitted, "… +" + std::to_string(trace_rows.size() - 7) + " ops (ctrl + t to expand)",
                   muted_foreground | TB_DIM);
        lines.push_back(std::move(omitted));
        emit_trace_row(trace_rows.back(), !has_detail);
    } else {
        for (std::size_t idx = 0; idx < trace_rows.size(); ++idx) {
            emit_trace_row(trace_rows[idx], !has_detail && idx + 1 == trace_rows.size());
        }
    }

    if (!has_detail) return;
    if (!show_full_output) {
        std::size_t detail_lines = static_cast<std::size_t>(std::count(detail.begin(), detail.end(), '\n'));
        if (detail.back() != '\n') ++detail_lines;
        StyledLine summary = lineWithPrefix({{.text = "  └ ", .foreground = faint_foreground}});
        appendSpan(
            summary,
            "Output " + std::to_string(detail_lines) + (detail_lines == 1 ? " line" : " lines") + " (ctrl + t to view)",
            muted_foreground | TB_DIM);
        lines.push_back(std::move(summary));
        return;
    }

    const StyledLine output_first = lineWithPrefix({{.text = "  └ ", .foreground = faint_foreground}});
    const StyledLine output_cont = lineWithPrefix({{.text = "    ", .foreground = faint_foreground}});
    appendLines(lines, wrapStyledText(detail, width, output_first, output_cont, muted_foreground));
}

void appendToolLines(std::vector<StyledLine>& lines, const UiEntry& entry, const int width,
                     const bool show_full_output) {
    if (entry.title == "execute") {
        appendCodeModeLines(lines, entry, width, show_full_output);
        return;
    }
    if (entry.finished && entry.succeeded && entry.edit) {
        appendEditLines(lines, *entry.edit, width);
        return;
    }
    const uintattr_t bullet_color = toolBulletColor(entry);
    const std::optional<std::string> command = bashCommand(entry);
    const std::string_view verb = toolVerb(entry, command.has_value());
    const StyledLine header = lineWithPrefix({
        {.text = "• ", .foreground = static_cast<uintattr_t>(bullet_color | TB_BOLD)},
        {.text = std::string(verb), .foreground = TB_DEFAULT | TB_BOLD},
    });
    const StyledLine continuation = lineWithPrefix({{.text = "  │ ", .foreground = faint_foreground}});
    if (command) {
        const std::vector<StyledSpan> highlighted = highlightShell(*command);
        appendLines(lines, wrapStyledSpans(highlighted, width, header, continuation));
    } else {
        appendLines(lines, wrapStyledText(toolInvocation(entry), width, header, continuation));
    }

    if (!entry.finished) {
        return;
    }
    const std::string_view output =
        entry.output.empty() ? std::string_view("(no output)") : std::string_view(entry.output);
    const StyledLine output_first = lineWithPrefix({{.text = "  └ ", .foreground = faint_foreground}});
    const StyledLine output_continuation = lineWithPrefix({{.text = "    ", .foreground = faint_foreground}});
    std::vector<StyledLine> output_lines =
        wrapStyledText(output, width, output_first, output_continuation, muted_foreground);
    if (!show_full_output) {
        output_lines = collapseToolOutput(std::move(output_lines));
    }
    appendLines(lines, std::move(output_lines));
}

void appendAssistantLines(std::vector<StyledLine>& lines, UiEntry& entry, const int width) {
    const int content_width = std::max(1, width - 2);
    MarkdownRenderCache& cache = entry.markdown_cache;
    if (cache.width != content_width || cache.source_size != entry.text.size()) {
        cache.lines = renderMarkdown(entry.text, content_width);
        cache.source_size = entry.text.size();
        cache.width = content_width;
    }

    bool first_content_line = true;
    for (const StyledLine& source : cache.lines) {
        if (source.spans.empty()) {
            lines.push_back(source);
            continue;
        }

        StyledLine line{
            .spans = {},
            .background = source.background,
            .fill_background = source.fill_background,
        };
        appendSpan(line, first_content_line ? "• " : "  ", first_content_line ? muted_foreground | TB_DIM : TB_DEFAULT);
        first_content_line = false;
        for (const StyledSpan& span : source.spans) {
            appendSpan(line, span.text, span.foreground);
        }
        lines.push_back(std::move(line));
    }
}

std::vector<StyledLine> renderEntryLines(std::deque<UiEntry>& entries, const bool tool_output_expanded,
                                         const int width) {
    std::vector<StyledLine> lines;
    const UiEntry* previous_entry = nullptr;
    for (UiEntry& entry : entries) {
        if (previous_entry != nullptr && previous_entry->kind == EntryKind::Tool && entry.kind == EntryKind::Tool) {
            // Tool output can be visually dense. Codex leaves a little
            // more air between consecutive calls than between other cells.
            lines.push_back({});
        }
        switch (entry.kind) {
            case EntryKind::User: {
                lines.push_back({
                    .spans = {},
                    .background = surface_background,
                    .fill_background = true,
                });
                const StyledLine first = lineWithPrefix({{.text = "› ", .foreground = TB_DEFAULT | TB_BOLD | TB_DIM}},
                                                        surface_background, true);
                const StyledLine continuation =
                    lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}, surface_background, true);
                appendLines(lines, wrapStyledText(entry.text, width, first, continuation));
                lines.push_back({
                    .spans = {},
                    .background = surface_background,
                    .fill_background = true,
                });
                lines.push_back({});
                break;
            }
            case EntryKind::Assistant:
                appendAssistantLines(lines, entry, width);
                lines.push_back({});
                break;
            case EntryKind::Tool:
                appendToolLines(lines, entry, width, tool_output_expanded);
                lines.push_back({});
                break;
            case EntryKind::Error:
                appendLines(lines, wrapStyledText(
                                       entry.text, width,
                                       lineWithPrefix({{.text = "✗ ", .foreground = error_foreground | TB_BOLD}}),
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}), error_foreground));
                lines.push_back({});
                break;
            case EntryKind::Notice:
                appendLines(lines, wrapStyledText(
                                       entry.text, width,
                                       lineWithPrefix({{.text = "• ", .foreground = muted_foreground | TB_DIM}}),
                                       lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}}), muted_foreground));
                lines.push_back({});
                break;
        }
        previous_entry = &entry;
    }
    if (!lines.empty() && lines.back().spans.empty() && lines.back().background == TB_DEFAULT) {
        lines.pop_back();
    }
    return lines;
}

std::vector<StyledLine> boardLines(const microgravity::SwarmSnapshot& swarm, const int width) {
    std::vector<StyledLine> lines;
    StyledLine header;
    appendSpan(header, "• ", muted_foreground | TB_DIM);
    appendSpan(header, "Swarm " + swarm.id + " board", TB_DEFAULT | TB_BOLD);
    appendSpan(header, " (" + std::to_string(swarm.board.size()) + " message(s))", muted_foreground | TB_DIM);
    lines.push_back(std::move(header));
    lines.push_back({});

    if (swarm.board.empty()) {
        StyledLine empty;
        appendSpan(empty, "  (no board messages yet — type below to broadcast to @all)", muted_foreground | TB_DIM);
        lines.push_back(std::move(empty));
        return lines;
    }

    for (const microgravity::SwarmBoardMessage& msg : swarm.board) {
        StyledLine meta;
        appendSpan(meta, "#" + std::to_string(msg.seq) + " ", faint_foreground);
        appendSpan(meta, msg.from, TB_DEFAULT | TB_BOLD);
        appendSpan(meta, " → ", faint_foreground);
        appendSpan(meta, msg.to, success_foreground);
        if (!msg.timestamp.empty()) {
            appendSpan(meta, "  " + msg.timestamp, muted_foreground | TB_DIM);
        }
        lines.push_back(std::move(meta));

        const StyledLine body_prefix = lineWithPrefix({{.text = "  ", .foreground = TB_DEFAULT}});
        appendLines(lines, wrapStyledText(msg.text, width, body_prefix, body_prefix));
        lines.push_back({});
    }
    if (!lines.empty() && lines.back().spans.empty() && lines.back().background == TB_DEFAULT) {
        lines.pop_back();
    }
    return lines;
}

std::vector<StyledLine> workerLines(UiState& state, const std::string_view worker_name, const int width) {
    std::vector<StyledLine> lines;
    if (state.swarm_snapshot) {
        for (const microgravity::SwarmWorkerSnapshot& worker : state.swarm_snapshot->workers) {
            if (worker.name != worker_name) continue;
            StyledLine header;
            appendSpan(header, "• ", muted_foreground | TB_DIM);
            appendSpan(header, "Worker " + worker.name, TB_DEFAULT | TB_BOLD);
            uintattr_t state_color = muted_foreground;
            if (worker.state == microgravity::SwarmWorkerState::Failed) {
                state_color = error_foreground;
            } else if (worker.state == microgravity::SwarmWorkerState::Waiting) {
                state_color = success_foreground;
            }
            appendSpan(header, " [" + std::string(microgravity::swarmWorkerStateName(worker.state)) + "]", state_color);
            std::string meta = " · ws=" + worker.workspace;
            if (!worker.branch.empty()) meta += " · " + worker.branch;
            if (worker.merged) meta += " · merged";
            if (!worker.current_tool.empty()) meta += " · " + worker.current_tool;
            appendSpan(header, meta, muted_foreground | TB_DIM);
            lines.push_back(std::move(header));
            lines.push_back({});
            break;
        }
    }

    WorkerPane* pane = findWorkerPane(state, worker_name);
    if (pane == nullptr || pane->transcript.empty()) {
        StyledLine waiting;
        appendSpan(waiting, "  (waiting for worker output — type below to message @" + std::string(worker_name) + ")",
                   muted_foreground | TB_DIM);
        lines.push_back(std::move(waiting));
        return lines;
    }

    appendLines(lines, renderEntryLines(pane->transcript, state.tool_output_expanded, width));
    return lines;
}

std::vector<StyledLine> transcriptLines(UiState& state, const int width) {
    if (state.swarm_snapshot) {
        if (state.active_view == "board") {
            return boardLines(*state.swarm_snapshot, width);
        }
        if (state.active_view != "coordinator") {
            return workerLines(state, state.active_view, width);
        }
    }
    return renderEntryLines(state.transcript, state.tool_output_expanded, width);
}

std::string_view swarmSpinnerFrame(const UiState& state) {
    constexpr std::array<std::string_view, 10> frames{"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    const auto elapsed = std::chrono::steady_clock::now() - state.ui_started_at;
    const auto ticks =
        std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() / 90);
    return frames.at(static_cast<std::size_t>(ticks) % frames.size());
}

StyledLine swarmBarLine(const UiState& state, const bool turn_active) {
    StyledLine line{
        .spans = {},
        .background = surface_background,
        .fill_background = true,
    };
    const std::string_view spin = swarmSpinnerFrame(state);

    const auto append_tab = [&](const bool active, const std::string_view key, const std::string_view label,
                                const std::string_view icon, const uintattr_t icon_color) {
        appendSpan(line, active ? " ▸" : "  ", active ? TB_DEFAULT | TB_BOLD : muted_foreground | TB_DIM);
        appendSpan(line, "[" + std::string(key) + "] ", active ? TB_DEFAULT | TB_BOLD : faint_foreground);
        appendSpan(line, label, active ? TB_DEFAULT | TB_BOLD : muted_foreground);
        if (!icon.empty()) {
            appendSpan(line, " " + std::string(icon), icon_color);
        }
    };

    append_tab(state.active_view == "coordinator", "0", "coord", turn_active ? spin : std::string_view(),
               TB_DEFAULT | TB_BOLD);

    if (state.swarm_snapshot) {
        const std::size_t count = std::min<std::size_t>(state.swarm_snapshot->workers.size(), 8);
        for (std::size_t idx = 0; idx < count; ++idx) {
            const microgravity::SwarmWorkerSnapshot& worker = state.swarm_snapshot->workers[idx];
            std::string_view icon;
            uintattr_t color = muted_foreground;
            switch (worker.state) {
                case microgravity::SwarmWorkerState::Working:
                    icon = spin;
                    color = TB_DEFAULT | TB_BOLD;
                    break;
                case microgravity::SwarmWorkerState::Waiting:
                    icon = "✓";
                    color = success_foreground;
                    break;
                case microgravity::SwarmWorkerState::Failed:
                    icon = "✗";
                    color = error_foreground;
                    break;
                case microgravity::SwarmWorkerState::Killed:
                    icon = "×";
                    color = faint_foreground;
                    break;
            }
            append_tab(state.active_view == worker.name, std::to_string(idx + 1), worker.name, icon, color);
        }

        const std::size_t board_count = state.swarm_snapshot->board.size();
        const std::string board_label = board_count > 0 ? ("board(" + std::to_string(board_count) + ")") : "board";
        append_tab(state.active_view == "board", "9", board_label, {}, muted_foreground);
    }

    appendSpan(line, "   Alt+0..9", muted_foreground | TB_DIM);
    return line;
}

StyledLine workingLine(const UiState& state) {
    const auto elapsed = std::chrono::steady_clock::now() - state.turn_started_at;
    const auto elapsed_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const bool solid_bullet = ((elapsed_milliseconds / 600) % 2) == 0;
    StyledLine line;
    appendSpan(line, solid_bullet ? "• " : "◦ ", solid_bullet ? TB_DEFAULT : muted_foreground | TB_DIM);

    constexpr std::string_view label = "Working";
    constexpr int padding = 10;
    constexpr int band_half_width = 5;
    const int period = static_cast<int>(label.size()) + (padding * 2);
    const int position = static_cast<int>((elapsed_milliseconds % 2000) * period / 2000);
    for (std::size_t index = 0; index < label.size(); ++index) {
        const int distance = std::abs(static_cast<int>(index) + padding - position);
        const uintattr_t shade = distance > band_half_width ? 242 : static_cast<uintattr_t>(255 - (distance * 2));
        appendSpan(line, label.substr(index, 1), shade | TB_BOLD);
    }

    const auto seconds = std::max<std::int64_t>(0, elapsed_milliseconds / 1000);
    appendSpan(line, " (" + std::to_string(seconds) + "s • esc / ctrl + c to interrupt)", muted_foreground | TB_DIM);
    return line;
}

// What the rows between the composer and the footer show.
enum class Overlay : std::uint8_t {
    None,
    CommandMenu,
    Picker,
    Permission,
};

StyledLine footerLine(const UiState& state, const bool turn_active, const Overlay overlay) {
    StyledLine line;
    if (!turn_active && state.status != "Ready") {
        appendSpan(line, "  " + state.status + "  ·  ", muted_foreground);
    } else {
        appendSpan(line, "  ", muted_foreground);
    }
    std::string model_badge = state.active_model.empty() ? std::string("antigravity") : state.active_model;
    if (!state.active_effort.empty()) model_badge += " " + state.active_effort;
    if (!state.active_mode.empty() && state.active_mode != "default") model_badge += " [" + state.active_mode + "]";
    appendSpan(line, model_badge + "  ·  ", muted_foreground);
    std::string_view keys = turn_active ? "esc / ctrl + c interrupt   ctrl + q quit"
                                        : "enter send   ctrl + j newline   ctrl + r reset   ctrl + d quit";
    if (overlay == Overlay::Permission) {
        keys = "↑ / ↓ select   enter confirm   esc cancel";
    } else if (overlay == Overlay::CommandMenu) {
        keys = "↑ / ↓ select   tab complete   enter run";
    } else if (overlay == Overlay::Picker) {
        keys = "↑ / ↓ select   enter choose   esc close";
    }
    appendSpan(line, keys, muted_foreground | TB_DIM);
    if (const std::size_t current_scroll = activeScrollValue(state); current_scroll != 0) {
        appendSpan(line, "   scroll " + std::to_string(current_scroll), muted_foreground | TB_DIM);
    }
    return line;
}

void drawLine(const int row, const StyledLine& line, const int width) {
    if (row < 0 || row >= tb_height()) {
        return;
    }
    if (line.fill_background) {
        for (int column = 0; column < width; ++column) {
            tb_set_cell(column, row, ' ', TB_DEFAULT, line.background);
        }
    }
    int column = 0;
    for (const StyledSpan& span : line.spans) {
        if (column >= width) {
            break;
        }
        tb_print(column, row, span.foreground, line.background, span.text.c_str());
        column += textWidth(span.text);
    }
}

// Index of the first of `rows` visible entries, chosen to keep the selected
// entry on screen.
std::size_t overlayWindowStart(const std::size_t selected, const std::size_t rows) {
    return selected >= rows ? selected - rows + 1 : 0;
}

void appendOverlayRow(std::vector<StyledLine>& lines, const bool selected, const std::string_view label,
                      const std::size_t label_width, const std::string_view description) {
    StyledLine line;
    appendSpan(line, selected ? "› " : "  ", selected ? TB_DEFAULT | TB_BOLD : muted_foreground);
    std::string padded(label);
    padded.resize(std::max(label_width, label.size()) + 3, ' ');
    appendSpan(line, padded, selected ? TB_DEFAULT | TB_BOLD : TB_DEFAULT);
    appendSpan(line, description, muted_foreground | TB_DIM);
    lines.push_back(std::move(line));
}

// The active permission prompt, open picker, or matching slash commands.
std::vector<StyledLine> overlayLines(const UiState& state, const microgravity::SlashCommandRegistry& commands) {
    std::vector<StyledLine> lines;
    if (state.permission) {
        const PermissionPrompt& prompt = *state.permission;
        StyledLine title;
        appendSpan(title, "  " + prompt.request.title, TB_DEFAULT | TB_BOLD);
        lines.push_back(std::move(title));
        if (!prompt.request.detail.empty()) {
            StyledLine detail;
            appendSpan(detail, "  " + prompt.request.detail, muted_foreground);
            lines.push_back(std::move(detail));
        }
        std::size_t label_width = 6;  // "Cancel"
        for (const microgravity::PermissionOption& option : prompt.request.options) {
            label_width = std::max(label_width, option.name.size());
        }
        const std::size_t total = prompt.request.options.size() + 1;
        const std::size_t rows = std::min(total, maximum_overlay_rows);
        const std::size_t start = overlayWindowStart(prompt.selected, rows);
        for (std::size_t index = start; index < start + rows; ++index) {
            if (index < prompt.request.options.size()) {
                const microgravity::PermissionOption& option = prompt.request.options[index];
                appendOverlayRow(lines, index == prompt.selected, option.name, label_width, option.warning);
            } else {
                appendOverlayRow(lines, index == prompt.selected, "Cancel", label_width, "cancel request");
            }
        }
        return lines;
    }

    if (state.picker) {
        const microgravity::OpenPicker& picker = *state.picker;
        StyledLine title;
        appendSpan(title, "  " + picker.title, TB_DEFAULT | TB_BOLD);
        lines.push_back(std::move(title));
        std::size_t label_width = 0;
        for (const microgravity::PickerOption& option : picker.options) {
            label_width = std::max(label_width, option.label.size());
        }
        const std::size_t rows = std::min(picker.options.size(), maximum_overlay_rows);
        const std::size_t start = overlayWindowStart(picker.selected, rows);
        for (std::size_t index = start; index < start + rows; ++index) {
            const microgravity::PickerOption& option = picker.options[index];
            appendOverlayRow(lines, index == picker.selected, option.label, label_width, option.description);
        }
        return lines;
    }

    const std::vector<const microgravity::SlashCommand*> matches = commands.completions(state.input);
    if (matches.empty()) return lines;
    std::vector<std::string> labels;
    std::size_t label_width = 0;
    for (const microgravity::SlashCommand* command : matches) {
        std::string label = "/" + std::string(command->name());
        if (!command->argumentHint().empty()) label += " " + std::string(command->argumentHint());
        label_width = std::max(label_width, label.size());
        labels.push_back(std::move(label));
    }
    const std::size_t selected = std::min(state.command_selection, matches.size() - 1);
    const std::size_t rows = std::min(matches.size(), maximum_overlay_rows);
    const std::size_t start = overlayWindowStart(selected, rows);
    for (std::size_t index = start; index < start + rows; ++index) {
        appendOverlayRow(lines, index == selected, labels[index], label_width, matches[index]->description());
    }
    return lines;
}

int renderAnimationFrame(const UiState& state, const bool turn_active) {
    bool drew = false;
    if (state.swarm_bar_row >= 0 && state.swarm_bar_row < tb_height() && state.swarm_snapshot) {
        drawLine(state.swarm_bar_row, swarmBarLine(state, turn_active), tb_width());
        drew = true;
    }
    if (turn_active && state.working_row >= 0 && state.working_row < tb_height()) {
        StyledLine line = workingLine(state);
        line.fill_background = true;
        drawLine(state.working_row, line, tb_width());
        drew = true;
    }
    return drew ? tb_present() : TB_OK;
}

// Row budget for everything below the transcript. Active turns use:
// transcript, spacer, Working, spacer, composer. The composer contributes its
// own shaded top padding.
struct ComposerLayout {
    int swarm_bar_rows = 0;
    int working_rows = 0;
    int composer_spacer_rows = 0;
    int footer_rows = 0;
    int composer_padding = 0;
    int prompt_rows = 0;
    int overlay_rows = 0;
    // First wrapped prompt line shown, chosen to keep the cursor visible.
    std::size_t prompt_start = 0;

    [[nodiscard]] int lowerRows() const {
        return working_rows + composer_spacer_rows + composer_padding + prompt_rows + overlay_rows + footer_rows;
    }
};

ComposerLayout composerLayout(const WrappedText& prompt, const int height, const bool turn_active,
                              const bool swarm_active, const std::size_t overlay_lines) {
    ComposerLayout layout;
    layout.swarm_bar_rows = swarm_active && height >= 6 ? 1 : 0;
    const int content_height = std::max(1, height - layout.swarm_bar_rows);
    layout.working_rows = turn_active && content_height >= 7 ? 3 : 0;
    // Without the active-turn area, keep one terminal-background row
    // between the transcript and the composer's shaded surface.
    layout.composer_spacer_rows = layout.working_rows == 0 && content_height >= 5 ? 1 : 0;
    layout.footer_rows = content_height >= 2 ? 1 : 0;
    layout.composer_padding = content_height >= 4 ? 2 : 0;
    const int available_prompt_rows = std::max(1, content_height - layout.working_rows - layout.composer_spacer_rows -
                                                      layout.footer_rows - layout.composer_padding);
    const int prompt_limit = std::min({maximum_prompt_rows, std::max(1, content_height / 3), available_prompt_rows});
    layout.prompt_rows = std::min(prompt_limit, static_cast<int>(prompt.lines.size()));

    const auto prompt_rows = static_cast<std::size_t>(layout.prompt_rows);
    if (prompt.lines.size() > prompt_rows) {
        const std::size_t last_start = prompt.lines.size() - prompt_rows;
        layout.prompt_start = std::min(prompt.cursor_line, last_start);
        if (prompt.cursor_line >= layout.prompt_start + prompt_rows) {
            layout.prompt_start = prompt.cursor_line - prompt_rows + 1;
        }
    }
    // The overlay takes what is left, keeping one transcript row.
    const int free_rows = std::max(0, content_height - layout.lowerRows() - 1);
    layout.overlay_rows = static_cast<int>(std::min(overlay_lines, static_cast<std::size_t>(free_rows)));
    return layout;
}

// Draws the bottom of the transcript into the body rows, honoring and
// clamping the scroll offset.
void drawTranscript(const int top_row, const int body_rows, UiState& state, const int width) {
    if (body_rows <= 0) return;
    const std::vector<StyledLine> transcript = transcriptLines(state, width);
    const auto visible_rows = static_cast<std::size_t>(body_rows);
    const std::size_t maximum_scroll = transcript.size() > visible_rows ? transcript.size() - visible_rows : 0;
    std::size_t& scroll = activeScroll(state);
    scroll = std::min(scroll, maximum_scroll);

    const std::size_t transcript_end = transcript.size() - scroll;
    const std::size_t transcript_start = transcript_end > visible_rows ? transcript_end - visible_rows : 0;
    int row = top_row + body_rows - static_cast<int>(transcript_end - transcript_start);
    for (std::size_t index = transcript_start; index < transcript_end; ++index, ++row) {
        if (row >= top_row) {
            drawLine(row, transcript[index], width);
        }
    }
}

void drawPrompt(const UiState& state, const WrappedText& prompt, const ComposerLayout& layout, const int prompt_top,
                const int width) {
    for (int prompt_row = 0; prompt_row < layout.prompt_rows; ++prompt_row) {
        const std::size_t index = layout.prompt_start + static_cast<std::size_t>(prompt_row);
        StyledLine line{
            .spans = {},
            .background = surface_background,
            .fill_background = true,
        };
        if (index == 0 && prompt.lines[index].starts_with("›")) {
            appendSpan(line, "›", TB_DEFAULT | TB_BOLD);
            appendSpan(line, std::string_view(prompt.lines[index]).substr(3));
        } else {
            appendSpan(line, prompt.lines[index]);
        }
        if (state.input.empty() && index == 0) {
            std::string placeholder = "Ask MicroGravity to do anything";
            if (state.swarm_snapshot) {
                if (state.active_view == "board") {
                    placeholder = "Broadcast to @all on swarm board...";
                } else if (state.active_view != "coordinator") {
                    placeholder = "Message @" + state.active_view + "...";
                } else {
                    placeholder = "Ask coordinator (swarm active)...";
                }
            }
            appendSpan(line, placeholder, muted_foreground | TB_DIM);
        }
        drawLine(prompt_top + prompt_row, line, width);
    }
}

int render(UiState& state, const microgravity::SlashCommandRegistry& commands, const bool turn_active) {
    const int width = tb_width();
    const int height = tb_height();
    if (width <= 0 || height <= 0) {
        return TB_OK;
    }

    int result = tb_clear();
    if (result != TB_OK) {
        return result;
    }

    const WrappedText prompt = wrapText(state.input, width, "› ", "  ", state.input_cursor);
    const std::vector<StyledLine> overlay = overlayLines(state, commands);
    const bool swarm_active = state.swarm_snapshot.has_value();
    const ComposerLayout layout = composerLayout(prompt, height, turn_active, swarm_active, overlay.size());

    if (layout.swarm_bar_rows != 0) {
        state.swarm_bar_row = 0;
        drawLine(0, swarmBarLine(state, turn_active), width);
    } else {
        state.swarm_bar_row = -1;
    }

    const int body_rows = std::max(0, height - layout.swarm_bar_rows - layout.lowerRows());
    drawTranscript(layout.swarm_bar_rows, body_rows, state, width);

    if (layout.working_rows != 0) {
        state.working_row = layout.swarm_bar_rows + body_rows + 1;
        drawLine(state.working_row, workingLine(state), width);
    } else {
        state.working_row = -1;
    }

    const int composer_top = layout.swarm_bar_rows + body_rows + layout.working_rows + layout.composer_spacer_rows;
    for (int composer_row = 0; composer_row < layout.composer_padding + layout.prompt_rows; ++composer_row) {
        drawLine(composer_top + composer_row, {.spans = {}, .background = surface_background, .fill_background = true},
                 width);
    }
    const int prompt_top = composer_top + (layout.composer_padding / 2);
    drawPrompt(state, prompt, layout, prompt_top, width);

    const int overlay_top = composer_top + layout.composer_padding + layout.prompt_rows;
    for (int overlay_row = 0; overlay_row < layout.overlay_rows; ++overlay_row) {
        drawLine(overlay_top + overlay_row, overlay[static_cast<std::size_t>(overlay_row)], width);
    }

    if (layout.footer_rows != 0) {
        Overlay shown = Overlay::None;
        if (state.permission) {
            shown = Overlay::Permission;
        } else if (state.picker) {
            shown = Overlay::Picker;
        } else if (!overlay.empty()) {
            shown = Overlay::CommandMenu;
        }
        drawLine(height - 1, footerLine(state, turn_active, shown), width);
    }

    const std::size_t visible_cursor_line = prompt.cursor_line - layout.prompt_start;
    tb_set_cursor(
        prompt.cursor_column,
        prompt_top + static_cast<int>(std::min(visible_cursor_line, static_cast<std::size_t>(layout.prompt_rows - 1))));
    result = tb_present();
    if (result == TB_OK) {
        state.dirty = false;
    }
    return result;
}

// The composer text with each paste label replaced by its pasted text.
std::string composerMessage(const UiState& state) {
    std::string message = state.input;
    for (const auto& [placeholder, paste] : state.pending_pastes) {
        const std::size_t position = message.find(placeholder);
        if (position != std::string::npos) {
            message.replace(position, placeholder.size(), paste);
        }
    }
    return message;
}

void clearComposer(UiState& state) {
    state.input.clear();
    state.pending_pastes.clear();
    state.input_cursor = 0;
}

void startTurnWithMessage(UiState& state, microgravity::GravityApi& api, TurnFuture& turn, std::string message) {
    if (turn.valid()) {
        state.status = "A turn is already running";
        state.dirty = true;
        return;
    }
    if (message.empty()) {
        state.status = "Enter a message first";
        state.dirty = true;
        return;
    }

    state.scroll = 0;
    addEntry(state, {
                        .kind = EntryKind::User,
                        .turn_id = {},
                        .call_id = {},
                        .title = "you",
                        .text = message,
                        .output = {},
                        .markdown_cache = {},
                        .edit = {},
                    });

    try {
        turn = std::async(std::launch::async,
                          [&api, message = std::move(message)] { return api.sendUserMessage(message); });
        state.turn_started_at = std::chrono::steady_clock::now();
        state.status = "Starting turn...";
    } catch (const std::exception& error) {
        addNoticeOnce(state, EntryKind::Error, std::string("Could not start turn: ") + error.what());
        state.status = "Could not start turn";
    } catch (...) {
        addNoticeOnce(state, EntryKind::Error, "Could not start turn");
        state.status = "Could not start turn";
    }
    state.dirty = true;
}

void startTurn(UiState& state, microgravity::GravityApi& api, TurnFuture& turn) {
    if (turn.valid()) {
        state.status = "A turn is already running";
        state.dirty = true;
        return;
    }
    if (state.input.empty()) {
        state.status = "Enter a message first";
        state.dirty = true;
        return;
    }

    std::string message = composerMessage(state);
    clearComposer(state);
    startTurnWithMessage(state, api, turn, std::move(message));
}

std::expected<std::string, std::string> activateSwarm(UiState& state, microgravity::GravityApi& api,
                                                      SwarmUiRuntime& swarm_ui, const TurnFuture& turn) {
    if (swarm_ui.manager) {
        return "Swarm " + swarm_ui.manager->id() + " is already active";
    }
    if (turn.valid()) {
        return std::unexpected("Wait for the active turn to finish before starting a swarm");
    }

    auto started = microgravity::SwarmManager::start({
        .base_config = api.config(),
        .max_workers = swarm_ui.max_workers,
        .on_worker_event =
            [&swarm_ui](const std::string_view worker, const microgravity::GravityEvent& event) {
                swarm_ui.pending_events.push(worker, event);
            },
        .on_state_change = [&swarm_ui] { swarm_ui.pending_events.markStateDirty(); },
    });
    if (!started) return std::unexpected("Could not start Swarm: " + started.error());

    auto attached =
        api.setExtraMcpServers({(*started)->mcpServerConfigFor("coordinator")}, (*started)->coordinatorInstructions());
    if (!attached) {
        (*started)->shutdown();
        return std::unexpected("Could not attach Swarm MCP server: " + attached.error());
    }

    swarm_ui.manager = std::move(*started);
    state.swarm_snapshot = swarm_ui.manager->snapshot();
    state.active_view = "coordinator";
    return "Swarm " + swarm_ui.manager->id() + " active (max " + std::to_string(swarm_ui.max_workers) +
           " workers). Use Alt+0..9, /board, or /swarm to switch views.";
}

void collectFinishedTurn(UiState& state, PendingEvents& pending, const microgravity::GravityApi& api,
                         TurnFuture& turn) {
    if (!turn.valid() || turn.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }

    try {
        TurnResult result = turn.get();
        applyPendingEvents(state, pending);
        if (!result) {
            addNoticeOnce(state, EntryKind::Error, result.error());
            if (state.status != "Turn interrupted") {
                state.status = "Turn failed";
            }
        }
    } catch (const std::exception& error) {
        addNoticeOnce(state, EntryKind::Error, std::string("Turn task failed: ") + error.what());
        state.status = "Turn failed";
    } catch (...) {
        addNoticeOnce(state, EntryKind::Error, "Turn task failed");
        state.status = "Turn failed";
    }

    syncFooterStatus(state, api);
    state.dirty = true;
}

void resetConversation(UiState& state, microgravity::GravityApi& api, const TurnFuture& turn) {
    if (turn.valid()) {
        state.status = "Interrupt the active turn before resetting";
        state.dirty = true;
        return;
    }

    auto reset = api.resetConversation();
    if (!reset) {
        state.status = reset.error();
    } else {
        state.transcript.clear();
        state.transcript_bytes = 0;
        state.scroll = 0;
        syncFooterStatus(state, api);
        state.status = "Conversation reset";
    }
    state.dirty = true;
}

template <typename... Handlers>
struct Overloaded : Handlers... {
    using Handlers::operator()...;
};

// The only place slash-command effects are carried out.
void applyCommandEffect(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                        microgravity::CommandEffect effect) {
    std::visit(
        Overloaded{
            [&state](microgravity::ShowNotice& notice) { addMessage(state, EntryKind::Notice, notice.text); },
            [&state](microgravity::ShowError& error) { addMessage(state, EntryKind::Error, error.text); },
            [&](microgravity::ResetConversation& /*reset*/) { resetConversation(state, api, turn); },
            [&state](microgravity::Quit& /*quit*/) { state.quitting = true; },
            [&state](microgravity::OpenPicker& picker) {
                if (picker.options.empty()) return;
                picker.selected = std::min(picker.selected, picker.options.size() - 1);
                state.picker = std::move(picker);
            },
            [&](microgravity::UpdateApi& update) {
                if (turn.valid()) {
                    addMessage(state, EntryKind::Error, "The agent cannot change while a turn is running");
                    return;
                }
                auto result = update.apply(api);
                addMessage(state, result ? EntryKind::Notice : EntryKind::Error, result ? *result : result.error());
            },
            [&](microgravity::StartSwarm& start) {
                const bool was_active = swarm_ui.manager != nullptr;
                if (!was_active) {
                    auto activated = activateSwarm(state, api, swarm_ui, turn);
                    if (!activated) {
                        addMessage(state, EntryKind::Error, activated.error());
                        return;
                    }
                    addMessage(state, EntryKind::Notice, *activated);
                }
                state.active_view = "coordinator";
                if (!start.goal.empty()) {
                    startTurnWithMessage(state, api, turn, std::move(start.goal));
                }
            },
            [&state](microgravity::SelectSwarmView& select) {
                state.active_view = std::move(select.target);
                state.status = "Viewing " + state.active_view;
            },
            [&](microgravity::KillSwarmWorker& kill) {
                if (!swarm_ui.manager) {
                    addMessage(state, EntryKind::Error, "Swarm is not active");
                    return;
                }
                auto killed = swarm_ui.manager->killWorker(kill.target, false);
                state.swarm_snapshot = swarm_ui.manager->snapshot();
                addMessage(state, killed ? EntryKind::Notice : EntryKind::Error, killed ? *killed : killed.error());
                state.status = killed ? *killed : killed.error();
            },
        },
        effect);
}

microgravity::CommandSnapshot commandSnapshot(const UiState& state, const microgravity::GravityApi& api,
                                              const SwarmUiRuntime& swarm_ui, const TurnFuture& turn) {
    microgravity::CommandSnapshot snapshot{
        .turn_running = turn.valid(),
        .agent = std::nullopt,
        .swarm = std::nullopt,
        .active_view = state.active_view,
    };
    if (!snapshot.turn_running) {
        if (auto status = api.status()) snapshot.agent = std::move(*status);
    }
    if (swarm_ui.manager) {
        snapshot.swarm = swarm_ui.manager->snapshot();
    }
    return snapshot;
}

bool runCommand(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                const microgravity::SlashCommandRegistry& commands, const std::string& line) {
    std::optional<std::vector<microgravity::CommandEffect>> effects =
        commands.dispatch(line, commandSnapshot(state, api, swarm_ui, turn));
    if (!effects) return false;
    clearComposer(state);
    activeScroll(state) = 0;
    for (microgravity::CommandEffect& effect : *effects) {
        applyCommandEffect(state, api, swarm_ui, turn, std::move(effect));
    }
    if (!turn.valid()) {
        syncFooterStatus(state, api);
    }
    state.dirty = true;
    return true;
}

void submitInput(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                 const microgravity::SlashCommandRegistry& commands) {
    if (state.input.starts_with('/') && runCommand(state, api, swarm_ui, turn, commands, composerMessage(state))) {
        return;
    }
    if (swarm_ui.manager && state.active_view != "coordinator") {
        if (state.input.empty()) {
            state.status = "Enter a message first";
            state.dirty = true;
            return;
        }
        std::string message = composerMessage(state);
        clearComposer(state);
        const std::string recipient = state.active_view == "board" ? std::string("@all") : ("@" + state.active_view);
        auto posted = swarm_ui.manager->postMessage("user", recipient, message);
        state.swarm_snapshot = swarm_ui.manager->snapshot();
        if (!posted) {
            addMessage(state, EntryKind::Error, posted.error());
            state.status = posted.error();
        } else {
            if (state.active_view != "board") {
                WorkerPane& pane = findOrCreateWorkerPane(state, state.active_view);
                pane.scroll = 0;
                addBufferEntry(pane.transcript, pane.transcript_bytes,
                               {
                                   .kind = EntryKind::User,
                                   .turn_id = {},
                                   .call_id = {},
                                   .title = "you",
                                   .text = std::move(message),
                                   .output = {},
                                   .markdown_cache = {},
                                   .edit = {},
                               });
            } else {
                state.board_scroll = 0;
            }
            state.status = *posted;
        }
        state.dirty = true;
        return;
    }
    startTurn(state, api, turn);
}

void setComposerText(UiState& state, std::string text) {
    state.input = std::move(text);
    state.input_cursor = state.input.size();
    state.dirty = true;
}

bool isScrollKey(const tb_event& event) {
    return event.key == TB_KEY_PGUP || event.key == TB_KEY_PGDN || event.key == TB_KEY_MOUSE_WHEEL_UP ||
           event.key == TB_KEY_MOUSE_WHEEL_DOWN;
}

bool handlePermissionKey(UiState& state, PendingPermission& pending_permission, const tb_event& event) {
    if (!state.permission || event.key == TB_KEY_CTRL_Q || event.key == TB_KEY_CTRL_L || isScrollKey(event)) {
        return false;
    }
    PermissionPrompt& prompt = *state.permission;
    const std::size_t total = prompt.request.options.size() + 1;
    if (event.key == TB_KEY_ARROW_UP) {
        prompt.selected = prompt.selected == 0 ? total - 1 : prompt.selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        prompt.selected = (prompt.selected + 1) % total;
    } else if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        pending_permission.resolve({.cancelled = true, .option_id = {}});
        state.permission.reset();
        state.status = "Permission cancelled";
    } else if (event.key == TB_KEY_ENTER) {
        if (prompt.selected < prompt.request.options.size()) {
            const std::string chosen = prompt.request.options[prompt.selected].option_id;
            pending_permission.resolve({.cancelled = false, .option_id = chosen});
        } else {
            pending_permission.resolve({.cancelled = true, .option_id = {}});
        }
        state.permission.reset();
        state.status = "Working...";
    }
    state.dirty = true;
    return true;
}

// An open picker is modal: it takes every key except quitting, redrawing
// and scrolling.
bool handlePickerKey(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                     const microgravity::SlashCommandRegistry& commands, const tb_event& event) {
    if (!state.picker || event.key == TB_KEY_CTRL_Q || event.key == TB_KEY_CTRL_L || isScrollKey(event)) {
        return false;
    }
    microgravity::OpenPicker& picker = *state.picker;
    if (event.key == TB_KEY_ARROW_UP) {
        picker.selected = picker.selected == 0 ? picker.options.size() - 1 : picker.selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        picker.selected = (picker.selected + 1) % picker.options.size();
    } else if (event.key == TB_KEY_ESC || event.key == TB_KEY_CTRL_C) {
        state.picker.reset();
    } else if (event.key == TB_KEY_ENTER) {
        const std::string line = std::move(picker.options[picker.selected].command);
        state.picker.reset();
        if (!runCommand(state, api, swarm_ui, turn, commands, line)) {
            addMessage(state, EntryKind::Error, "Unknown command '" + line + "'");
        }
    }
    state.dirty = true;
    return true;
}

// Up and Down select a command, Tab completes its name, and Enter runs it.
bool handleCommandMenuKey(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                          const microgravity::SlashCommandRegistry& commands, const tb_event& event) {
    const std::vector<const microgravity::SlashCommand*> matches = commands.completions(state.input);
    if (matches.empty()) return false;
    const std::size_t selected = std::min(state.command_selection, matches.size() - 1);
    const microgravity::SlashCommand& command = *matches[selected];
    if (event.key == TB_KEY_ARROW_UP) {
        state.command_selection = selected == 0 ? matches.size() - 1 : selected - 1;
    } else if (event.key == TB_KEY_ARROW_DOWN) {
        state.command_selection = (selected + 1) % matches.size();
    } else if (event.key == TB_KEY_TAB) {
        const bool takes_arguments = !command.argumentHint().empty();
        setComposerText(state, "/" + std::string(command.name()) + (takes_arguments ? " " : ""));
    } else if (event.key == TB_KEY_ENTER) {
        setComposerText(state, "/" + std::string(command.name()));
        submitInput(state, api, swarm_ui, turn, commands);
    } else {
        return false;
    }
    state.dirty = true;
    return true;
}

void eraseBeforeCursor(UiState& state) {
    if (state.input_cursor == 0) {
        return;
    }
    const std::size_t previous = previousUtf8(state.input, state.input_cursor);
    eraseInputRange(state, previous, state.input_cursor);
}

void erasePreviousWord(UiState& state) {
    if (state.input_cursor == 0) {
        return;
    }
    const std::size_t start = previousWord(state.input, state.input_cursor);
    eraseInputRange(state, start, state.input_cursor);
}

void eraseAtCursor(UiState& state) {
    if (state.input_cursor >= state.input.size()) {
        return;
    }
    const std::size_t next = nextUtf8(state.input, state.input_cursor);
    eraseInputRange(state, state.input_cursor, next);
}

void appendPastedKey(UiState& state, const tb_event& event) {
    if (event.key == TB_KEY_ENTER) {
        state.paste += '\r';
    } else if (event.key == TB_KEY_CTRL_J) {
        state.paste += '\n';
    } else if (event.key == TB_KEY_TAB) {
        state.paste += '\t';
    } else if (event.ch != 0) {
        std::array<char, 7> utf8{};
        const int length = tb_utf8_unicode_to_char(utf8.data(), event.ch);
        if (length > 0) {
            state.paste.append(utf8.data(), static_cast<std::size_t>(length));
        }
    }
}

void moveInputCursor(UiState& state, const std::size_t cursor) {
    state.input_cursor = cursor;
    state.dirty = true;
}

bool hasAlt(const tb_event& event) { return (event.mod & TB_MOD_ALT) != 0; }

bool handleSwarmKey(UiState& state, const SwarmUiRuntime& swarm_ui, const tb_event& event) {
    if (!swarm_ui.manager || !hasAlt(event) || event.ch < '0' || event.ch > '9') return false;
    if (event.ch == '0') {
        state.active_view = "coordinator";
        state.status = "Viewing coordinator";
        state.dirty = true;
        return true;
    }
    if (event.ch == '9') {
        state.active_view = "board";
        state.status = "Viewing board";
        state.dirty = true;
        return true;
    }
    const auto worker_idx = static_cast<std::size_t>(event.ch - '1');
    if (state.swarm_snapshot && worker_idx < state.swarm_snapshot->workers.size()) {
        state.active_view = state.swarm_snapshot->workers[worker_idx].name;
        state.status = "Viewing " + state.active_view;
        state.dirty = true;
    }
    return true;
}

// Quit, line jumps, and the Escape-prefixed word jumps many terminals send for
// option-left and option-right.
bool handleQuitOrJumpKey(UiState& state, const tb_event& event) {
    if (event.key == TB_KEY_CTRL_Q) {
        state.quitting = true;
        return true;
    }
    if (event.key == TB_KEY_CTRL_A) {
        moveInputCursor(state, lineStart(state.input, state.input_cursor));
        return true;
    }
    if (event.key == TB_KEY_CTRL_E) {
        moveInputCursor(state, lineEnd(state.input, state.input_cursor));
        return true;
    }
    if (hasAlt(event) && (event.ch == 'b' || event.ch == 'B')) {
        // Many terminals encode option-left as escape followed by "b".
        moveInputCursor(state, previousWord(state.input, state.input_cursor));
        return true;
    }
    if (hasAlt(event) && (event.ch == 'f' || event.ch == 'F')) {
        // Likewise, option-right is commonly sent as meta-f.
        moveInputCursor(state, nextWord(state.input, state.input_cursor));
        return true;
    }
    return false;
}

void interruptOrClearInput(UiState& state, microgravity::GravityApi& api, const TurnFuture& turn) {
    if (turn.valid()) {
        api.interrupt();
        state.status = "Interrupting turn...";
    } else if (!state.input.empty() || !state.pending_pastes.empty()) {
        state.input.clear();
        state.pending_pastes.clear();
        state.input_cursor = 0;
        state.status = "Input cleared";
    }
    state.dirty = true;
}

// Interrupting, quitting with Ctrl-D, resetting, and erasing to either end
// of the input.
bool handleControlKey(UiState& state, microgravity::GravityApi& api, const TurnFuture& turn, const tb_event& event) {
    if (event.key == TB_KEY_CTRL_C || event.key == TB_KEY_ESC) {
        interruptOrClearInput(state, api, turn);
        return true;
    }
    if (event.key == TB_KEY_CTRL_D) {
        if (!turn.valid() && state.input.empty()) {
            state.quitting = true;
        } else {
            eraseAtCursor(state);
        }
        return true;
    }
    if (event.key == TB_KEY_CTRL_R) {
        resetConversation(state, api, turn);
        return true;
    }
    if (event.key == TB_KEY_CTRL_U) {
        eraseInputRange(state, 0, state.input_cursor);
        return true;
    }
    if (event.key == TB_KEY_CTRL_K) {
        eraseInputRange(state, state.input_cursor, state.input.size());
        return true;
    }
    return false;
}

// Redraw, tool output expansion, newlines, sending, and character erases.
bool handleEditKey(UiState& state, microgravity::GravityApi& api, SwarmUiRuntime& swarm_ui, TurnFuture& turn,
                   const microgravity::SlashCommandRegistry& commands, const tb_event& event) {
    if (event.key == TB_KEY_CTRL_L) {
        tb_invalidate();
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_CTRL_T) {
        state.tool_output_expanded = !state.tool_output_expanded;
        activeScroll(state) = 0;
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_CTRL_J) {
        insertCodepoint(state, '\n');
        return true;
    }
    if (event.key == TB_KEY_ENTER) {
        submitInput(state, api, swarm_ui, turn, commands);
        return true;
    }
    if (event.key == TB_KEY_BACKSPACE || event.key == TB_KEY_BACKSPACE2) {
        if (hasAlt(event)) {
            erasePreviousWord(state);
        } else {
            eraseBeforeCursor(state);
        }
        return true;
    }
    if (event.key == TB_KEY_DELETE) {
        eraseAtCursor(state);
        return true;
    }
    return false;
}

bool handleCursorKey(UiState& state, const tb_event& event) {
    const bool word_jump = (event.mod & (TB_MOD_ALT | TB_MOD_CTRL)) != 0;
    if (event.key == TB_KEY_ARROW_LEFT) {
        moveInputCursor(state, word_jump ? previousWord(state.input, state.input_cursor)
                                         : previousUtf8(state.input, state.input_cursor));
        return true;
    }
    if (event.key == TB_KEY_ARROW_RIGHT) {
        moveInputCursor(
            state, word_jump ? nextWord(state.input, state.input_cursor) : nextUtf8(state.input, state.input_cursor));
        return true;
    }
    if (hasAlt(event) && event.key == TB_KEY_ARROW_UP) {
        moveInputCursor(state, lineStart(state.input, state.input_cursor));
        return true;
    }
    if (hasAlt(event) && event.key == TB_KEY_ARROW_DOWN) {
        moveInputCursor(state, lineEnd(state.input, state.input_cursor));
        return true;
    }
    if (event.key == TB_KEY_HOME) {
        moveInputCursor(state, 0);
        return true;
    }
    if (event.key == TB_KEY_END) {
        moveInputCursor(state, state.input.size());
        return true;
    }
    if (event.key == TB_KEY_ARROW_UP) {
        moveInputCursor(state, moveCursorVertically(state.input, state.input_cursor, VerticalDirection::Up));
        return true;
    }
    if (event.key == TB_KEY_ARROW_DOWN) {
        moveInputCursor(state, moveCursorVertically(state.input, state.input_cursor, VerticalDirection::Down));
        return true;
    }
    return false;
}

// Page keys scroll by a screen, the mouse wheel by three rows.
bool handleScrollKey(UiState& state, const tb_event& event) {
    const auto page = static_cast<std::size_t>(std::max(1, tb_height() - 3));
    if (event.key == TB_KEY_PGUP || event.key == TB_KEY_MOUSE_WHEEL_UP) {
        const std::size_t amount = event.key == TB_KEY_MOUSE_WHEEL_UP ? 3 : page;
        activeScroll(state) += amount;
        state.dirty = true;
        return true;
    }
    if (event.key == TB_KEY_PGDN || event.key == TB_KEY_MOUSE_WHEEL_DOWN) {
        const std::size_t amount = event.key == TB_KEY_MOUSE_WHEEL_DOWN ? 3 : page;
        std::size_t& scroll = activeScroll(state);
        scroll = scroll > amount ? scroll - amount : 0;
        state.dirty = true;
        return true;
    }
    return false;
}

void handleKey(UiState& state, PendingPermission& pending_permission, microgravity::GravityApi& api,
               SwarmUiRuntime& swarm_ui, TurnFuture& turn, const microgravity::SlashCommandRegistry& commands,
               const tb_event& event) {
    const std::size_t input_size = state.input.size();
    const bool handled = handlePermissionKey(state, pending_permission, event) ||
                         handlePickerKey(state, api, swarm_ui, turn, commands, event) ||
                         handleCommandMenuKey(state, api, swarm_ui, turn, commands, event) ||
                         handleSwarmKey(state, swarm_ui, event) || handleQuitOrJumpKey(state, event) ||
                         handleControlKey(state, api, turn, event) ||
                         handleEditKey(state, api, swarm_ui, turn, commands, event) || handleCursorKey(state, event) ||
                         handleScrollKey(state, event);
    if (!handled && event.ch != 0 && (tb_iswprint(event.ch) != 0)) {
        insertCodepoint(state, event.ch);
    }
    // Editing the filter starts the command menu from its first entry.
    if (state.input.size() != input_size) state.command_selection = 0;
}

void stopActiveTurn(UiState& state, PendingEvents& pending, PendingPermission& pending_permission,
                    microgravity::GravityApi& api, TurnFuture& turn) {
    pending_permission.cancelAll();
    if (!turn.valid()) {
        return;
    }
    api.interrupt();
    turn.wait();
    collectFinishedTurn(state, pending, api, turn);
}

// Applies one terminal event. Keys between the bracketed-paste markers are
// collected into the pending paste instead of being handled as keys.
void handleEvent(UiState& state, PendingPermission& pending_permission, microgravity::GravityApi& api,
                 SwarmUiRuntime& swarm_ui, TurnFuture& turn, const microgravity::SlashCommandRegistry& commands,
                 const tb_event& event) {
    if (event.type == microgravity::terminal::paste_start_event) {
        state.paste.clear();
        state.pasting = true;
    } else if (event.type == microgravity::terminal::paste_end_event) {
        if (state.pasting) {
            insertPaste(state);
            state.pasting = false;
        }
    } else if (state.pasting && event.type == TB_EVENT_KEY) {
        appendPastedKey(state, event);
    } else if (event.type == TB_EVENT_KEY || event.type == TB_EVENT_MOUSE) {
        handleKey(state, pending_permission, api, swarm_ui, turn, commands, event);
    } else if (event.type == TB_EVENT_RESIZE) {
        state.dirty = true;
    }
}

// Enables mouse input, bracketed paste, and 256-color output.
std::expected<void, std::string> configureTerminal() {
    tb_set_input_mode(TB_INPUT_ESC | TB_INPUT_MOUSE);
    const int paste_mode = microgravity::terminal::enableBracketedPaste();
    if (paste_mode != TB_OK) {
        return std::unexpected("Could not enable terminal paste handling: " + std::string(tb_strerror(paste_mode)));
    }
    const int output_mode = tb_set_output_mode(TB_OUTPUT_256);
    if (output_mode != TB_OK) {
        return std::unexpected("Could not enable 256-color terminal output: " + std::string(tb_strerror(output_mode)));
    }
    return {};
}

}  // namespace

namespace microgravity {

std::expected<void, std::string> runInteractive(GravityApiConfig config, const SlashCommandRegistry& commands,
                                                const UiOptions& options) {
    PendingEvents pending;
    PendingPermission pending_permission;
    SwarmUiRuntime swarm_ui;
    swarm_ui.max_workers = options.max_workers;

    UiState state;
    if (options.start_swarm) {
        auto started = SwarmManager::start({
            .base_config = config,
            .max_workers = swarm_ui.max_workers,
            .on_worker_event = [&swarm_ui](const std::string_view worker,
                                           const GravityEvent& event) { swarm_ui.pending_events.push(worker, event); },
            .on_state_change = [&swarm_ui] { swarm_ui.pending_events.markStateDirty(); },
        });
        if (!started) return std::unexpected("Could not start Swarm: " + started.error());
        swarm_ui.manager = std::move(*started);
        config.extra_mcp_servers.push_back(swarm_ui.manager->mcpServerConfigFor("coordinator"));
        config.extra_system_prompt = swarm_ui.manager->coordinatorInstructions();
        state.swarm_snapshot = swarm_ui.manager->snapshot();
    }

    config.permission_handler = [&pending_permission](const PermissionRequest& request, std::stop_token stop_token) {
        return pending_permission.ask(request, std::move(stop_token));
    };

    GravityEventEmitter emitter([&pending](const GravityEvent& event) { pending.push(event); });
    state.active_model = config.model;
    state.active_effort = config.reasoning_effort;
    state.active_mode = config.mode;
    GravityApi api(std::move(config), emitter);
    TurnFuture turn;

    auto history = loadSavedHistory(state, api);
    if (!history) return std::unexpected(history.error());
    syncFooterStatus(state, api);

    const int initialized = tb_init();
    if (initialized != TB_OK) {
        return std::unexpected("Could not initialize terminal UI: " + std::string(tb_strerror(initialized)));
    }
    const TerminalGuard terminal;
    auto configured = configureTerminal();
    if (!configured) return configured;

    if (swarm_ui.manager) {
        addMessage(state, EntryKind::Notice,
                   "Swarm " + swarm_ui.manager->id() + " active (max " + std::to_string(swarm_ui.max_workers) +
                       " workers). Use Alt+0..9, /board, or /swarm to switch views.");
    }
    if (options.initial_prompt && !options.initial_prompt->empty()) {
        startTurnWithMessage(state, api, turn, *options.initial_prompt);
    }

    std::string terminal_error;
    while (!state.quitting) {
        applyPendingEvents(state, pending);
        applyPendingSwarmUpdates(state, swarm_ui);
        syncPermissionPrompt(state, pending_permission);
        collectFinishedTurn(state, pending, api, turn);

        if (state.dirty) {
            const int rendered = render(state, commands, turn.valid());
            if (rendered != TB_OK) {
                terminal_error = "Could not render terminal UI: " + std::string(tb_strerror(rendered));
                break;
            }
        }

        const bool animating = turn.valid() || anyWorkerWorking(state);
        tb_event event{};
        const int polled = tb_peek_event(&event, animating ? animation_frame_milliseconds : idle_poll_milliseconds);
        if (polled == TB_OK) {
            handleEvent(state, pending_permission, api, swarm_ui, turn, commands, event);
        } else if (polled == TB_ERR_NO_EVENT && animating) {
            const int animated = renderAnimationFrame(state, turn.valid());
            if (animated != TB_OK) {
                terminal_error = "Could not render terminal animation: " + std::string(tb_strerror(animated));
                break;
            }
        } else if (polled != TB_ERR_NO_EVENT && (polled != TB_ERR_POLL || tb_last_errno() != EINTR)) {
            terminal_error = "Could not read terminal input: " + std::string(tb_strerror(polled));
            break;
        }
    }

    stopActiveTurn(state, pending, pending_permission, api, turn);
    api.shutdown();
    if (swarm_ui.manager) swarm_ui.manager->shutdown();
    if (!terminal_error.empty()) {
        return std::unexpected(std::move(terminal_error));
    }
    return {};
}

}  // namespace microgravity
