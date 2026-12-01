// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "api.h"
#include "swarm.h"

namespace microgravity {

// Slash commands never change the UI or the agent themselves. A command
// returns effects, plain descriptions of what should happen, and the
// interactive UI is the only place that carries them out.

struct ShowNotice {
    std::string text;
};

struct ShowError {
    std::string text;
};

struct ResetConversation {};

struct Quit {};

// One choice in a picker. Choosing it runs `command` exactly as if the user
// had typed it, so a picker needs no callbacks and validation stays in the
// command.
struct PickerOption {
    std::string label;
    std::string description;
    std::string command;
};

struct OpenPicker {
    std::string title;
    std::vector<PickerOption> options;
    std::size_t selected = 0;
};

// Changes agent settings on the UI thread when no turn is running.
struct UpdateApi {
    std::function<std::expected<std::string, std::string>(GravityApi&)> apply;
};

struct StartSwarm {
    std::string goal;
};

struct SelectSwarmView {
    std::string target;
};

struct KillSwarmWorker {
    std::string target;
};

using CommandEffect = std::variant<ShowNotice, ShowError, ResetConversation, Quit, OpenPicker, UpdateApi, StartSwarm,
                                   SelectSwarmView, KillSwarmWorker>;

// The facts a command may read. `agent` is empty while a turn is running.
struct CommandSnapshot {
    bool turn_running = false;
    std::optional<GravityApiStatus> agent;
    std::optional<SwarmSnapshot> swarm;
    std::string active_view = "coordinator";
};

class SlashCommand {
public:
    SlashCommand() = default;
    virtual ~SlashCommand() = default;
    SlashCommand(const SlashCommand&) = delete;
    SlashCommand& operator=(const SlashCommand&) = delete;
    SlashCommand(SlashCommand&&) = delete;
    SlashCommand& operator=(SlashCommand&&) = delete;

    // Lowercase letters, digits and '-', typed after the '/'.
    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual std::string_view description() const = 0;
    // Shown after the name in the menu, such as "[level]". Empty means no args.
    [[nodiscard]] virtual std::string_view argumentHint() const { return {}; }
    [[nodiscard]] virtual bool availableDuringTurn() const { return false; }
    [[nodiscard]] virtual std::vector<CommandEffect> run(std::string_view arguments,
                                                         const CommandSnapshot& snapshot) const = 0;
};

class SlashCommandRegistry {
public:
    std::expected<void, std::string> add(std::shared_ptr<const SlashCommand> command);

    [[nodiscard]] std::optional<std::vector<CommandEffect>> dispatch(std::string_view input,
                                                                     const CommandSnapshot& snapshot) const;

    [[nodiscard]] std::vector<const SlashCommand*> completions(std::string_view input) const;

private:
    std::vector<std::shared_ptr<const SlashCommand>> commands_;
};

std::expected<SlashCommandRegistry, std::string> makeBuiltinSlashCommands();

}  // namespace microgravity
