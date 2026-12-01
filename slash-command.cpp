// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "slash-command.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "api.h"
#include "codemode.h"
#include "swarm.h"

namespace {

using microgravity::CommandEffect;
using microgravity::CommandSnapshot;
using microgravity::ConfigChoice;

constexpr std::string_view whitespace = " \t\r\n";

bool isNameCharacter(const char character) {
    return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-';
}

bool isValidName(const std::string_view name) { return !name.empty() && std::ranges::all_of(name, isNameCharacter); }

struct CommandLine {
    std::string_view name;
    std::string_view arguments;
};

std::optional<CommandLine> parseCommandLine(const std::string_view input) {
    if (!input.starts_with('/')) return std::nullopt;
    const std::string_view rest = input.substr(1);
    const std::size_t name_end = std::min(rest.find_first_of(whitespace), rest.size());
    std::string_view arguments = rest.substr(name_end);
    const std::size_t first = arguments.find_first_not_of(whitespace);
    arguments = first == std::string_view::npos ? std::string_view{} : arguments.substr(first);
    arguments = arguments.substr(0, arguments.find_last_not_of(whitespace) + 1);
    return CommandLine{.name = rest.substr(0, name_end), .arguments = arguments};
}

std::string groupDigits(const std::size_t value) {
    const std::string digits = std::to_string(value);
    std::string grouped;
    for (std::size_t index = 0; index < digits.size(); ++index) {
        if (index != 0 && (digits.size() - index) % 3 == 0) grouped += ',';
        grouped += digits[index];
    }
    return grouped;
}

class ModelCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "model"; }
    [[nodiscard]] std::string_view description() const override { return "Choose the Antigravity model"; }
    [[nodiscard]] std::string_view argumentHint() const override { return "[name]"; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.agent) return {microgravity::ShowError{"The agent status is not available"}};
        const microgravity::GravityApiStatus& agent = *snapshot.agent;
        if (agent.models.empty()) {
            return {microgravity::ShowError{"/model: the ACP server did not advertise a model list"}};
        }
        if (arguments.empty()) {
            microgravity::OpenPicker picker{.title = "Model", .options = {}, .selected = 0};
            for (const ConfigChoice& model : agent.models) {
                const bool current = model.value == agent.model;
                if (current) picker.selected = picker.options.size();
                std::string desc = model.label != model.value ? model.label : std::string();
                if (current) {
                    if (desc.empty()) {
                        desc = "current";
                    } else {
                        desc += " (current)";
                    }
                }
                picker.options.push_back({
                    .label = model.value,
                    .description = std::move(desc),
                    .command = "/model " + model.value,
                });
            }
            return {std::move(picker)};
        }
        return {microgravity::UpdateApi{
            [model = std::string(arguments)](microgravity::GravityApi& api) -> std::expected<std::string, std::string> {
                auto changed = api.setModel(model);
                if (!changed) return std::unexpected("/model: " + changed.error());
                return "Model set to " + api.model();
            }}};
    }
};

class EffortCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "effort"; }
    [[nodiscard]] std::string_view description() const override { return "Choose the thinking level"; }
    [[nodiscard]] std::string_view argumentHint() const override { return "[level]"; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.agent) return {microgravity::ShowError{"The agent status is not available"}};
        const microgravity::GravityApiStatus& agent = *snapshot.agent;
        if (agent.efforts.empty()) {
            return {microgravity::ShowError{"/effort: the current model does not expose a thinking level option"}};
        }
        if (arguments.empty()) {
            microgravity::OpenPicker picker{.title = "Thinking effort", .options = {}, .selected = 0};
            for (const ConfigChoice& choice : agent.efforts) {
                const bool current = choice.value == agent.reasoning_effort;
                if (current) picker.selected = picker.options.size();
                std::string desc = choice.label != choice.value ? choice.label : std::string();
                if (current) {
                    if (desc.empty()) {
                        desc = "current";
                    } else {
                        desc += " (current)";
                    }
                }
                picker.options.push_back({
                    .label = choice.value,
                    .description = std::move(desc),
                    .command = "/effort " + choice.value,
                });
            }
            return {std::move(picker)};
        }
        return {microgravity::UpdateApi{
            [level = std::string(arguments)](microgravity::GravityApi& api) -> std::expected<std::string, std::string> {
                auto changed = api.setReasoningEffort(level);
                if (!changed) return std::unexpected("/effort: " + changed.error());
                return "Thinking effort set to " + api.reasoningEffort();
            }}};
    }
};

class ModeCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "mode"; }
    [[nodiscard]] std::string_view description() const override { return "Choose the execution mode"; }
    [[nodiscard]] std::string_view argumentHint() const override { return "[name]"; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.agent) return {microgravity::ShowError{"The agent status is not available"}};
        const microgravity::GravityApiStatus& agent = *snapshot.agent;
        if (agent.modes.empty()) {
            return {microgravity::ShowError{"/mode: the ACP server did not advertise execution modes"}};
        }
        if (arguments.empty()) {
            microgravity::OpenPicker picker{.title = "Execution mode", .options = {}, .selected = 0};
            for (const ConfigChoice& choice : agent.modes) {
                const bool current = choice.value == agent.mode;
                if (current) picker.selected = picker.options.size();
                std::string desc;
                if (!choice.description.empty()) {
                    desc = choice.description;
                } else if (choice.label != choice.value) {
                    desc = choice.label;
                }
                if (current) {
                    if (desc.empty()) {
                        desc = "current";
                    } else {
                        desc += " (current)";
                    }
                }
                picker.options.push_back({
                    .label = choice.value,
                    .description = std::move(desc),
                    .command = "/mode " + choice.value,
                });
            }
            return {std::move(picker)};
        }
        return {microgravity::UpdateApi{
            [mode = std::string(arguments)](microgravity::GravityApi& api) -> std::expected<std::string, std::string> {
                auto changed = api.setMode(mode);
                if (!changed) return std::unexpected("/mode: " + changed.error());
                return "Execution mode set to " + api.mode();
            }}};
    }
};

class NewCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "new"; }
    [[nodiscard]] std::string_view description() const override { return "Start a new conversation"; }

    [[nodiscard]] std::vector<CommandEffect> run(std::string_view /*arguments*/,
                                                 const CommandSnapshot& /*snapshot*/) const override {
        return {microgravity::ResetConversation{}};
    }
};

class StatusCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "status"; }
    [[nodiscard]] std::string_view description() const override {
        return "Show the Antigravity session, model, effort and mode";
    }

    [[nodiscard]] std::vector<CommandEffect> run(std::string_view /*arguments*/,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.agent) return {microgravity::ShowError{"The agent status is not available"}};
        const microgravity::GravityApiStatus& agent = *snapshot.agent;
        std::string text = "Backend: " + agent.agent_name;
        if (!agent.agent_version.empty()) text += " " + agent.agent_version;
        if (!agent.session_id.empty()) text += "\nSession: " + agent.session_id;
        text += "\nModel: " + (agent.model.empty() ? std::string("(default)") : agent.model);
        if (!agent.reasoning_effort.empty()) text += "\nThinking effort: " + agent.reasoning_effort;
        if (!agent.mode.empty()) text += "\nMode: " + agent.mode;
        text += "\nCode Mode: " + std::string(microgravity::codeModeName(agent.code_mode));
        if (snapshot.swarm) {
            std::size_t active = 0;
            for (const microgravity::SwarmWorkerSnapshot& worker : snapshot.swarm->workers) {
                if (worker.state != microgravity::SwarmWorkerState::Killed) ++active;
            }
            text += "\nSwarm: active (" + snapshot.swarm->id + ", " + std::to_string(active) + " active / " +
                    std::to_string(snapshot.swarm->workers.size()) + " worker(s), " +
                    std::to_string(snapshot.swarm->board.size()) + " board msg(s))";
        }
        text += "\nSaved turns: " + std::to_string(agent.saved_turns);
        if (agent.context_tokens > 0 || agent.context_limit_tokens > 0) {
            text += "\nContext: " + groupDigits(agent.context_tokens);
            if (agent.context_limit_tokens > 0) {
                text += " of " + groupDigits(agent.context_limit_tokens);
            }
            text += " tokens";
        }
        return {microgravity::ShowNotice{std::move(text)}};
    }
};

microgravity::OpenPicker makeSwarmViewPicker(const microgravity::SwarmSnapshot& swarm,
                                             const std::string_view active_view) {
    microgravity::OpenPicker picker{.title = "Swarm (" + swarm.id + ")", .options = {}, .selected = 0};
    picker.options.push_back({
        .label = "coordinator",
        .description = active_view == "coordinator" ? "Coordinator transcript (current)" : "Coordinator transcript",
        .command = "/view coordinator",
    });
    if (active_view == "board") picker.selected = picker.options.size();
    picker.options.push_back({
        .label = "board",
        .description =
            std::to_string(swarm.board.size()) + " board message(s)" + (active_view == "board" ? " (current)" : ""),
        .command = "/view board",
    });
    for (const microgravity::SwarmWorkerSnapshot& worker : swarm.workers) {
        if (active_view == worker.name) picker.selected = picker.options.size();
        std::string desc(microgravity::swarmWorkerStateName(worker.state));
        if (!worker.branch.empty()) desc += " · " + worker.branch;
        if (worker.merged) desc += " · merged";
        if (!worker.current_tool.empty()) desc += " · " + worker.current_tool;
        if (active_view == worker.name) desc += " (current)";
        picker.options.push_back({
            .label = worker.name,
            .description = std::move(desc),
            .command = "/view " + worker.name,
        });
    }
    return picker;
}

class SwarmCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "swarm"; }
    [[nodiscard]] std::string_view description() const override {
        return "Start Swarm mode or pick a worker/board view";
    }
    [[nodiscard]] std::string_view argumentHint() const override { return "[goal]"; }
    [[nodiscard]] bool availableDuringTurn() const override { return true; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (arguments.empty() && snapshot.swarm) {
            return {makeSwarmViewPicker(*snapshot.swarm, snapshot.active_view)};
        }
        return {microgravity::StartSwarm{.goal = std::string(arguments)}};
    }
};

class BoardCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "board"; }
    [[nodiscard]] std::string_view description() const override { return "View the shared swarm message board"; }
    [[nodiscard]] bool availableDuringTurn() const override { return true; }

    [[nodiscard]] std::vector<CommandEffect> run(std::string_view /*arguments*/,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.swarm) {
            return {microgravity::ShowError{"Swarm is not active; run /swarm first"}};
        }
        return {microgravity::SelectSwarmView{.target = "board"}};
    }
};

class ViewCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "view"; }
    [[nodiscard]] std::string_view description() const override {
        return "Switch pane between coordinator, board, or a worker";
    }
    [[nodiscard]] std::string_view argumentHint() const override { return "[name]"; }
    [[nodiscard]] bool availableDuringTurn() const override { return true; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.swarm) {
            return {microgravity::ShowError{"Swarm is not active; run /swarm first"}};
        }
        if (arguments.empty()) {
            return {makeSwarmViewPicker(*snapshot.swarm, snapshot.active_view)};
        }
        if (arguments == "coordinator" || arguments == "coord") {
            return {microgravity::SelectSwarmView{.target = "coordinator"}};
        }
        if (arguments == "board") {
            return {microgravity::SelectSwarmView{.target = "board"}};
        }
        const bool known = std::ranges::any_of(
            snapshot.swarm->workers,
            [arguments](const microgravity::SwarmWorkerSnapshot& worker) { return worker.name == arguments; });
        if (!known) {
            return {microgravity::ShowError{"Unknown swarm view '" + std::string(arguments) + "'"}};
        }
        return {microgravity::SelectSwarmView{.target = std::string(arguments)}};
    }
};

class KillCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "kill"; }
    [[nodiscard]] std::string_view description() const override { return "Stop a swarm worker or all workers"; }
    [[nodiscard]] std::string_view argumentHint() const override { return "[name|all]"; }
    [[nodiscard]] bool availableDuringTurn() const override { return true; }

    [[nodiscard]] std::vector<CommandEffect> run(const std::string_view arguments,
                                                 const CommandSnapshot& snapshot) const override {
        if (!snapshot.swarm) {
            return {microgravity::ShowError{"Swarm is not active; run /swarm first"}};
        }
        if (!arguments.empty()) {
            return {microgravity::KillSwarmWorker{.target = std::string(arguments)}};
        }
        microgravity::OpenPicker picker{.title = "Stop swarm worker", .options = {}, .selected = 0};
        for (const microgravity::SwarmWorkerSnapshot& worker : snapshot.swarm->workers) {
            if (worker.state == microgravity::SwarmWorkerState::Killed) continue;
            picker.options.push_back({
                .label = worker.name,
                .description = std::string(microgravity::swarmWorkerStateName(worker.state)),
                .command = "/kill " + worker.name,
            });
        }
        if (picker.options.empty()) {
            return {microgravity::ShowNotice{"No active swarm workers to stop"}};
        }
        picker.options.push_back({
            .label = "all",
            .description = "Stop all active workers",
            .command = "/kill all",
        });
        return {std::move(picker)};
    }
};

class QuitCommand final : public microgravity::SlashCommand {
public:
    [[nodiscard]] std::string_view name() const override { return "quit"; }
    [[nodiscard]] std::string_view description() const override { return "Exit MicroGravity"; }
    [[nodiscard]] bool availableDuringTurn() const override { return true; }

    [[nodiscard]] std::vector<CommandEffect> run(std::string_view /*arguments*/,
                                                 const CommandSnapshot& /*snapshot*/) const override {
        return {microgravity::Quit{}};
    }
};

}  // namespace

namespace microgravity {

std::expected<void, std::string> SlashCommandRegistry::add(std::shared_ptr<const SlashCommand> command) {
    if (!command) return std::unexpected("Slash command cannot be null");
    const std::string_view name = command->name();
    if (!isValidName(name)) {
        return std::unexpected("Invalid slash command name '" + std::string(name) + "'");
    }
    const bool duplicate =
        std::ranges::any_of(commands_, [name](const auto& existing) { return existing->name() == name; });
    if (duplicate) return std::unexpected("Duplicate slash command '/" + std::string(name) + "'");
    commands_.push_back(std::move(command));
    return {};
}

std::optional<std::vector<CommandEffect>> SlashCommandRegistry::dispatch(const std::string_view input,
                                                                         const CommandSnapshot& snapshot) const {
    const std::optional<CommandLine> line = parseCommandLine(input);
    if (!line) return std::nullopt;
    const auto found =
        std::ranges::find_if(commands_, [line](const auto& command) { return command->name() == line->name; });
    if (found == commands_.end()) return std::nullopt;

    const SlashCommand& command = **found;
    const std::string quoted = "'/" + std::string(command.name()) + "'";
    if (snapshot.turn_running && !command.availableDuringTurn()) {
        return std::vector<CommandEffect>{ShowError{quoted + " is not available while a turn is running"}};
    }
    if (command.argumentHint().empty() && !line->arguments.empty()) {
        return std::vector<CommandEffect>{ShowError{quoted + " takes no arguments"}};
    }
    return command.run(line->arguments, snapshot);
}

std::vector<const SlashCommand*> SlashCommandRegistry::completions(const std::string_view input) const {
    std::vector<const SlashCommand*> matches;
    if (!input.starts_with('/')) return matches;
    const std::string_view prefix = input.substr(1);
    if (!std::ranges::all_of(prefix, isNameCharacter)) return matches;
    for (const auto& command : commands_) {
        if (command->name().starts_with(prefix)) matches.push_back(command.get());
    }
    return matches;
}

std::expected<SlashCommandRegistry, std::string> makeBuiltinSlashCommands() {
    SlashCommandRegistry registry;
    for (std::shared_ptr<const SlashCommand> command : {
             std::shared_ptr<const SlashCommand>(std::make_shared<ModelCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<EffortCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<ModeCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<NewCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<SwarmCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<BoardCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<ViewCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<KillCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<StatusCommand>()),
             std::shared_ptr<const SlashCommand>(std::make_shared<QuitCommand>()),
         }) {
        auto added = registry.add(std::move(command));
        if (!added) return std::unexpected(added.error());
    }
    return registry;
}

}  // namespace microgravity
