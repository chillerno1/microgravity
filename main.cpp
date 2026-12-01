// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigwait here.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "api.h"
#include "codemode.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "json.h"
#include "response-item.h"
#include "slash-command.h"
#include "swarm.h"
#include "ui.h"

namespace {

std::string effortValueList() {
    std::string list;
    for (const std::string_view value : microgravity::knownEffortValues()) {
        if (!list.empty()) list += ", ";
        list += value;
    }
    return list;
}

void printUsage(const std::string_view executable) {
    std::cout << "Usage:\n"
              << "  " << executable << " login\n"
              << "  " << executable << " logout\n"
              << "  " << executable << " models\n"
              << "  " << executable << " list [--remote]\n"
              << "  " << executable << " show ID\n"
              << "  " << executable << " [OPTIONS] resume ID [PROMPT]\n"
              << "  " << executable << " [OPTIONS] serve [resume ID]\n"
              << "  " << executable << " [OPTIONS] swarm [PROMPT]\n"
              << "  " << executable << " mcp-codemode [--cwd DIR] [--add-dir DIR]\n"
              << "  " << executable << " mcp-swarm --socket PATH --member NAME\n"
              << "  " << executable << " [OPTIONS]\n"
              << "  " << executable << " [OPTIONS] PROMPT\n"
              << "\n"
              << "Options:\n"
              << "  --model MODEL                  Select the Antigravity model\n"
              << "  --effort EFFORT                Select the thinking level\n"
              << "  --mode MODE                    Select the execution mode\n"
              << "  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)\n"
              << "  --no-codemode                  Disable built-in Code Mode (same as --codemode off)\n"
              << "  --swarm                        Enable built-in Swarm coordinator MCP\n"
              << "  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)\n"
              << "  --yolo                         Auto-approve tool permission requests\n"
              << "  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp\n"
              << "  --sandbox                      Run agy acp with terminal sandbox enabled\n"
              << "  --add-dir DIR                  Add an extra workspace directory (repeatable)\n"
              << "  --agent NAME                   Select the Antigravity agent profile\n"
              << "  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,\n"
              << "                                 gemini-api-key, agent-platform)\n"
              << "\n"
              << "Effort values: " << effortValueList() << "\n"
              << "  MICROGRAVITY_EFFORT selects the effort when --effort is absent.\n"
              << "  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).\n";
}

int fail(const std::string_view message) {
    std::cerr << message << '\n';
    return 1;
}

struct AgentRequest {
    std::string model;
    bool model_explicit = false;
    std::string reasoning_effort;
    bool reasoning_effort_explicit = false;
    std::string mode;
    bool mode_explicit = false;
    microgravity::CodeMode code_mode = microgravity::CodeMode::Soft;
    bool code_mode_explicit = false;
    std::string auth_method;
    std::string agent_name;
    std::vector<std::string> add_dirs;
    bool yolo = false;
    bool dangerously_skip_permissions = false;
    bool sandbox = false;
    bool swarm = false;
    std::size_t max_workers = 4;
    bool headless_prompt = false;
    bool serve = false;
    std::optional<std::string> resume_id;
    std::optional<std::string> prompt;
};

std::expected<std::string, std::string> takeOptionValue(const std::span<char* const> arguments, std::size_t& argument,
                                                        const std::string_view flag, const std::string_view what) {
    ++argument;
    if (argument == arguments.size()) {
        return std::unexpected(std::string(flag) + " requires " + std::string(what));
    }
    const std::string_view value(arguments[argument]);
    if (value.empty() || value.starts_with("--")) {
        return std::unexpected(std::string(flag) + " requires " + std::string(what));
    }
    ++argument;
    return std::string(value);
}

std::expected<void, std::string> parseAgentOptions(const std::span<char* const> arguments, std::size_t& argument,
                                                   AgentRequest& request) {
    while (argument < arguments.size()) {
        const std::string_view flag(arguments[argument]);
        if (flag == "--model") {
            auto value = takeOptionValue(arguments, argument, flag, "a model name");
            if (!value) return std::unexpected(value.error());
            request.model = std::move(*value);
            request.model_explicit = true;
        } else if (flag == "--effort") {
            ++argument;
            if (argument == arguments.size()) {
                return std::unexpected("--effort requires an effort value (expected one of: " + effortValueList() +
                                       ")");
            }
            auto valid = microgravity::validateEffortValue(arguments[argument], "--effort");
            if (!valid) return std::unexpected(valid.error());
            request.reasoning_effort = arguments[argument];
            ++argument;
            request.reasoning_effort_explicit = true;
        } else if (flag == "--mode") {
            auto value = takeOptionValue(arguments, argument, flag, "a mode name");
            if (!value) return std::unexpected(value.error());
            request.mode = std::move(*value);
            request.mode_explicit = true;
        } else if (flag == "--codemode") {
            auto value = takeOptionValue(arguments, argument, flag, "a codemode value (soft, strict, off)");
            if (!value) return std::unexpected(value.error());
            auto parsed = microgravity::parseCodeMode(*value, "--codemode");
            if (!parsed) return std::unexpected(parsed.error());
            request.code_mode = *parsed;
            request.code_mode_explicit = true;
        } else if (flag.starts_with("--codemode=")) {
            const std::string_view value = flag.substr(std::string_view("--codemode=").size());
            auto parsed = microgravity::parseCodeMode(value, "--codemode");
            if (!parsed) return std::unexpected(parsed.error());
            request.code_mode = *parsed;
            request.code_mode_explicit = true;
            ++argument;
        } else if (flag == "--no-codemode") {
            request.code_mode = microgravity::CodeMode::Off;
            request.code_mode_explicit = true;
            ++argument;
        } else if (flag == "--swarm") {
            request.swarm = true;
            ++argument;
        } else if (flag == "--max-workers") {
            auto value = takeOptionValue(arguments, argument, flag, "a worker count (1-8)");
            if (!value) return std::unexpected(value.error());
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(value->c_str(), &end, 10);
            if (end == value->c_str() || *end != '\0' || parsed == 0 || parsed > 8) {
                return std::unexpected("--max-workers must be an integer between 1 and 8");
            }
            request.max_workers = parsed;
        } else if (flag == "--auth-method") {
            auto value = takeOptionValue(arguments, argument, flag, "an auth method");
            if (!value) return std::unexpected(value.error());
            request.auth_method = std::move(*value);
        } else if (flag == "--agent") {
            auto value = takeOptionValue(arguments, argument, flag, "an agent name");
            if (!value) return std::unexpected(value.error());
            request.agent_name = std::move(*value);
        } else if (flag == "--add-dir") {
            auto value = takeOptionValue(arguments, argument, flag, "a directory path");
            if (!value) return std::unexpected(value.error());
            request.add_dirs.push_back(std::move(*value));
        } else if (flag == "--yolo") {
            request.yolo = true;
            ++argument;
        } else if (flag == "--dangerously-skip-permissions") {
            request.yolo = true;
            request.dangerously_skip_permissions = true;
            ++argument;
        } else if (flag == "--sandbox") {
            request.sandbox = true;
            ++argument;
        } else if (flag == "-p" || flag == "--print" || flag == "--prompt") {
            // Convenience alias matching `agy -p`: treat remaining args as headless prompt.
            request.headless_prompt = true;
            ++argument;
            break;
        } else if (flag != "--" && flag.starts_with("--")) {
            return std::unexpected("Unknown option: " + std::string(flag));
        } else {
            break;
        }
    }
    return {};
}

std::expected<AgentRequest, std::string> parseAgentRequest(const std::span<char* const> arguments) {
    AgentRequest request;
    std::size_t argument = 1;
    bool stopped_options = false;

    while (argument < arguments.size()) {
        const std::size_t before = argument;
        if (std::string_view(arguments[argument]) == "--") {
            ++argument;
            stopped_options = true;
            break;
        }
        auto options = parseAgentOptions(arguments, argument, request);
        if (!options) return std::unexpected(options.error());
        if (request.headless_prompt) {
            stopped_options = true;
            break;
        }
        if (argument > before) continue;

        const std::string_view token(arguments[argument]);
        if (token == "swarm" && !request.swarm) {
            request.swarm = true;
            ++argument;
        } else if (token == "serve" && !request.serve) {
            request.serve = true;
            ++argument;
        } else if (token == "resume" && !request.resume_id) {
            ++argument;
            if (argument == arguments.size() || std::string_view(arguments[argument]).empty() ||
                std::string_view(arguments[argument]).starts_with("--")) {
                return std::unexpected("resume requires a conversation ID");
            }
            request.resume_id = arguments[argument];
            ++argument;
        } else {
            break;
        }
    }

    if (!stopped_options && argument < arguments.size()) {
        auto trailing = parseAgentOptions(arguments, argument, request);
        if (!trailing) return std::unexpected(trailing.error());
    }

    std::string prompt;
    for (const std::string_view word : arguments.subspan(std::min(argument, arguments.size()))) {
        if (!prompt.empty()) {
            prompt += ' ';
        }
        prompt += word;
    }
    if (request.serve && !prompt.empty()) return std::unexpected("serve does not take a prompt");
    if (!prompt.empty()) request.prompt = std::move(prompt);
    return request;
}

std::vector<std::string> splitWhitespaceArgs(const std::string_view text) {
    std::vector<std::string> parts;
    std::size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n')) ++pos;
        if (pos == text.size()) break;
        const std::size_t start = pos;
        while (pos < text.size() && text[pos] != ' ' && text[pos] != '\t' && text[pos] != '\n') ++pos;
        parts.emplace_back(text.substr(start, pos - start));
    }
    return parts;
}

microgravity::GravityApiConfig baseAcpConfig() {
    microgravity::GravityApiConfig config;
    if (const char* cmd = std::getenv("MICROGRAVITY_ACP_COMMAND"); cmd != nullptr && *cmd != '\0') {
        config.acp_command = cmd;
    }
    if (const char* args = std::getenv("MICROGRAVITY_ACP_ARGS"); args != nullptr) {
        config.acp_args = splitWhitespaceArgs(args);
    }
    if (const char* auth = std::getenv("MICROGRAVITY_AUTH_METHOD"); auth != nullptr && *auth != '\0') {
        config.auth_method = auth;
    }
    return config;
}

std::expected<std::filesystem::path, std::string> conversationPath(const std::string_view id) {
    if (id.empty() || id.contains('/') || id == "." || id == "..") {
        return std::unexpected("Invalid conversation ID");
    }
    auto directory = microgravity::conversationDirectory();
    if (!directory) return std::unexpected(directory.error());
    std::filesystem::path filename(id);
    if (filename.extension() != ".jsonl") filename += ".jsonl";
    std::filesystem::path path = *directory / filename;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::unexpected("Conversation '" + std::string(id) + "' was not found");
    }
    return path;
}

int listSavedConversations(const bool remote) {
    if (remote) {
        auto sessions = microgravity::listRemoteSessions(baseAcpConfig());
        if (!sessions) return fail(sessions.error());
        for (const microgravity::RemoteSessionSummary& session : *sessions) {
            std::cout << session.session_id << '\t' << session.updated_at << '\t' << session.cwd << '\t'
                      << session.title << '\n';
        }
        return 0;
    }
    auto directory = microgravity::conversationDirectory();
    if (!directory) return fail(directory.error());
    auto conversations = microgravity::listConversations(*directory);
    if (!conversations) return fail(conversations.error());
    for (const microgravity::ConversationSummary& conversation : *conversations) {
        std::cout << conversation.metadata.id << '\t' << conversation.metadata.created_at << '\t'
                  << conversation.metadata.model << '\t' << conversation.metadata.working_directory << '\n';
    }
    return 0;
}

std::expected<void, std::string> printSavedTurn(const microgravity::SavedTurn& turn) {
    for (const std::string& item : turn.items) {
        auto message = microgravity::responseMessage(item);
        if (!message) return std::unexpected(message.error());
        if (const auto& found = *message) {
            std::cout << found->role << ": " << found->text << '\n';
            continue;
        }
        auto call = microgravity::responseToolCall(item);
        if (!call) return std::unexpected(call.error());
        if (const auto& found = *call) {
            std::cout << "tool " << found->name << ": " << found->arguments << '\n';
            continue;
        }
        auto output = microgravity::responseToolOutput(item);
        if (!output) return std::unexpected(output.error());
        if (const auto& found = *output) {
            std::cout << "tool output " << found->call_id << ": " << found->output << '\n';
        }
    }
    return {};
}

int showSavedConversation(const std::string_view id) {
    auto path = conversationPath(id);
    if (!path) return fail(path.error());
    auto file = microgravity::ConversationFile::openReadOnly(*path);
    if (!file) return fail(file.error());
    auto resumed = file->resume();
    if (!resumed) return fail(resumed.error());
    auto turns = file->readTurnsBefore(file->turnCount(), std::numeric_limits<std::size_t>::max());
    if (!turns) return fail(turns.error());
    for (const microgravity::SavedTurn& turn : *turns) {
        auto printed = printSavedTurn(turn);
        if (!printed) return fail(printed.error());
    }
    return 0;
}

int runLogin() {
    const microgravity::GravityApiConfig config = baseAcpConfig();
    std::vector<std::string> args = config.acp_args;
    args.emplace_back("--login");

    std::vector<std::string> storage;
    storage.reserve(args.size() + 1);
    storage.push_back(config.acp_command);
    for (const std::string& arg : args) storage.push_back(arg);
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& item : storage) argv.push_back(item.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        return fail("Could not start Antigravity login: " + std::generic_category().message(errno));
    }
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        const char* msg = "microgravity: could not execute 'agy acp --login' (is Antigravity CLI installed?)\n";
        [[maybe_unused]] const ssize_t ignored = ::write(STDERR_FILENO, msg, std::strlen(msg));
        std::_Exit(127);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return fail("Failed waiting for login process: " + std::generic_category().message(errno));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

int runLogout() {
    auto logged_out = microgravity::logoutAntigravity(baseAcpConfig());
    if (!logged_out) return fail("Logout failed: " + logged_out.error());
    std::cout << "Logged out.\n";
    return 0;
}

int runModels() {
    microgravity::GravityApiConfig config = baseAcpConfig();
    config.persist_conversation = false;
    config.code_mode = microgravity::CodeMode::Off;
    microgravity::GravityApi agent(std::move(config));
    if (auto ready = agent.initializeConversation(); !ready) {
        return fail(ready.error());
    }
    auto st = agent.status();
    agent.shutdown();
    if (!st) return fail(st.error());

    for (const microgravity::ConfigChoice& model : st->models) {
        const char marker = (model.value == st->model) ? '*' : ' ';
        std::cout << marker << ' ' << model.value;
        if (!model.label.empty() && model.label != model.value) {
            std::cout << '\t' << model.label;
        }
        std::cout << '\n';
    }
    if (!st->efforts.empty()) {
        std::cout << "\nThinking efforts:";
        for (const microgravity::ConfigChoice& effort : st->efforts) {
            std::cout << ' ' << effort.value;
            if (effort.value == st->reasoning_effort) std::cout << '*';
        }
        std::cout << '\n';
    }
    return 0;
}

class HeadlessInterrupts {
public:
    explicit HeadlessInterrupts(microgravity::GravityApi& agent) {
        sigemptyset(&signals_);
        for (const int signal_number : {SIGINT, SIGTERM}) {
            struct sigaction action = {};
            if (sigaction(signal_number, nullptr, &action) == 0 && action.sa_handler != SIG_IGN) {
                sigaddset(&signals_, signal_number);
                wake_signal_ = signal_number;
            }
        }
        if (wake_signal_ == 0) return;
        pthread_sigmask(SIG_BLOCK, &signals_, nullptr);
        watcher_ = std::thread([this, &agent] {
            for (bool interrupted = false;; interrupted = true) {
                int signal_number = 0;
                if (sigwait(&signals_, &signal_number) != 0 || done_) return;
                if (interrupted) std::_Exit(128 + signal_number);
                agent.interrupt();
            }
        });
    }

    ~HeadlessInterrupts() {
        if (!watcher_.joinable()) return;
        done_ = true;
        pthread_kill(watcher_.native_handle(), wake_signal_);
        watcher_.join();
        pthread_sigmask(SIG_UNBLOCK, &signals_, nullptr);
    }

    HeadlessInterrupts(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts& operator=(const HeadlessInterrupts&) = delete;
    HeadlessInterrupts(HeadlessInterrupts&&) = delete;
    HeadlessInterrupts& operator=(HeadlessInterrupts&&) = delete;

private:
    sigset_t signals_{};
    int wake_signal_ = 0;
    std::atomic<bool> done_{false};
    std::thread watcher_;
};

microgravity::PermissionDecision promptPermissionOnTty(const microgravity::PermissionRequest& request,
                                                       std::stop_token stop_token) {
    if (stop_token.stop_requested() || request.options.empty()) {
        return {.cancelled = true, .option_id = {}};
    }
    const bool interactive_stdio = ::isatty(STDIN_FILENO) != 0 && ::isatty(STDERR_FILENO) != 0;
    std::ifstream tty_in;
    std::ofstream tty_out;
    if (interactive_stdio) {
        tty_in.open("/dev/tty");
        tty_out.open("/dev/tty");
    }
    if (!interactive_stdio || !tty_in || !tty_out) {
        std::cerr << "[permission denied in non-interactive mode: " << request.title
                  << "; re-run with --yolo to auto-approve]\n";
        for (const microgravity::PermissionOption& option : request.options) {
            if (option.kind == "reject_once" || option.kind == "reject_always") {
                return {.cancelled = false, .option_id = option.option_id};
            }
        }
        return {.cancelled = true, .option_id = {}};
    }

    tty_out << "\n[MicroGravity] " << request.title << '\n';
    if (!request.detail.empty()) {
        tty_out << "  " << request.detail << '\n';
    }
    for (std::size_t index = 0; index < request.options.size(); ++index) {
        tty_out << "  " << (index + 1) << ") " << request.options[index].name;
        if (!request.options[index].warning.empty()) {
            tty_out << " (" << request.options[index].warning << ")";
        }
        tty_out << '\n';
    }
    tty_out << "Choice [1-" << request.options.size() << ", c to cancel]: " << std::flush;

    std::string line;
    if (!std::getline(tty_in, line) || stop_token.stop_requested()) {
        return {.cancelled = true, .option_id = {}};
    }
    if (line.empty() || line == "c" || line == "C") {
        return {.cancelled = true, .option_id = {}};
    }
    const unsigned long choice = std::strtoul(line.c_str(), nullptr, 10);
    if (choice >= 1 && choice <= request.options.size()) {
        return {.cancelled = false, .option_id = request.options[choice - 1].option_id};
    }
    return {.cancelled = true, .option_id = {}};
}

int runPrompt(microgravity::GravityApiConfig config, const std::string_view prompt, const bool swarm_enabled,
              const std::size_t max_workers) {
    config.permission_handler = promptPermissionOnTty;
    std::mutex log_mutex;
    std::unique_ptr<microgravity::SwarmManager> swarm;
    if (swarm_enabled) {
        auto started = microgravity::SwarmManager::start({
            .base_config = config,
            .max_workers = max_workers,
            .on_worker_event =
                [&log_mutex](const std::string_view worker_name, const microgravity::GravityEvent& event) {
                    if (event.type == microgravity::GravityEventType::ToolStarted) {
                        const std::lock_guard lock(log_mutex);
                        std::cerr << "[swarm " << worker_name << " tool " << event.tool_name << "] " << event.text
                                  << '\n';
                    } else if (event.type == microgravity::GravityEventType::ToolFinished) {
                        const std::lock_guard lock(log_mutex);
                        std::cerr << "[swarm " << worker_name << " tool " << event.tool_name
                                  << (event.succeeded ? " completed]" : " failed]") << '\n';
                    } else if (event.type == microgravity::GravityEventType::Error) {
                        const std::lock_guard lock(log_mutex);
                        std::cerr << "[swarm " << worker_name << " error] " << event.text << '\n';
                    }
                },
            .on_state_change = {},
        });
        if (!started) return fail("Could not start Swarm: " + started.error());
        swarm = std::move(*started);
        config.extra_mcp_servers.push_back(swarm->mcpServerConfigFor("coordinator"));
        config.extra_system_prompt = swarm->coordinatorInstructions();
    }

    bool received_text = false;
    microgravity::GravityEventEmitter events([&received_text, &log_mutex](const microgravity::GravityEvent& event) {
        switch (event.type) {
            case microgravity::GravityEventType::TextDelta:
                std::cout << event.text << std::flush;
                received_text = true;
                break;
            case microgravity::GravityEventType::ToolStarted: {
                const std::lock_guard lock(log_mutex);
                std::cerr << "\n[tool " << event.tool_name << "] " << event.text << '\n';
                break;
            }
            case microgravity::GravityEventType::ToolFinished: {
                const std::lock_guard lock(log_mutex);
                std::cerr << "[tool " << event.tool_name << (event.succeeded ? " completed]" : " failed]") << ' '
                          << event.text << '\n';
                break;
            }
            default: break;
        }
    });

    microgravity::GravityApi agent(std::move(config), events);
    std::expected<microgravity::GravityApiResponse, std::string> response;
    {
        const HeadlessInterrupts interrupts(agent);
        response = agent.sendUserMessage(prompt);
    }
    agent.shutdown();
    if (swarm) swarm->shutdown();
    int status = 0;
    if (!response) {
        status = fail("Agent failed: " + response.error());
    } else {
        if (!received_text && !response->text.empty()) {
            std::cout << response->text;
        }
        if (received_text || !response->text.empty()) {
            std::cout << '\n';
        }
    }
    return status;
}

constexpr std::array<std::pair<std::string_view, std::string_view>, 8> json_events{{
    {"turn_started", ""},
    {"thought_delta", "text"},
    {"text_delta", "text"},
    {"tool_started", "args"},
    {"tool_finished", "output"},
    {"turn_completed", "text"},
    {"turn_interrupted", "reason"},
    {"error", "message"},
}};

void appendEdit(std::string& line, const microgravity::EditResult& edit) {
    const auto add = [&line](const char prefix, const std::string& text) {
        if (line.back() != '[') line += ',';
        microgravity::json::appendString(line, prefix + text);
    };
    line += R"(,"edit":{"path":)";
    microgravity::json::appendString(line, edit.path);
    line += R"(,"hunks":[)";
    for (const microgravity::EditHunk& hunk : edit.hunks) {
        if (line.back() != '[') line += ',';
        line += R"({"old_start":)" + std::to_string(hunk.old_start) + R"(,"new_start":)" +
                std::to_string(hunk.new_start) + R"(,"lines":[)";
        if (const auto& before = hunk.context_before) add(' ', *before);
        for (const std::string& text : hunk.removed_lines) add('-', text);
        for (const std::string& text : hunk.added_lines) add('+', text);
        if (const auto& after = hunk.context_after) add(' ', *after);
        line += "]}";
    }
    line += "]}";
}

std::string jsonEvent(const microgravity::GravityEvent& event, const std::string_view id = {}) {
    const auto& [name, text_key] = json_events.at(static_cast<std::size_t>(event.type));
    std::string line = R"({"event":")" + std::string(name) + '"';
    const auto member = [&line](const std::string_view key, const std::string_view value) {
        if (key.empty() || value.empty()) return;
        line.append(",\"").append(key).append("\":");
        microgravity::json::appendString(line, value);
    };
    if (!id.empty()) line.append(R"(,"id":)").append(id);
    member("turn", event.turn_id);
    member("call", event.call_id);
    member("tool", event.tool_name);
    member(text_key, event.text);
    if (event.type == microgravity::GravityEventType::ToolFinished)
        line += event.succeeded ? R"(,"ok":true)" : R"(,"ok":false)";
    if (event.edit) appendEdit(line, *event.edit);
    return line + '}';
}

std::string jsonPermissionRequestEvent(const microgravity::PermissionRequest& request) {
    std::string line = R"({"event":"permission_request","request_id":)";
    microgravity::json::appendString(line, request.request_id);
    line += R"(,"call":)";
    microgravity::json::appendString(line, request.tool_call_id);
    line += R"(,"title":)";
    microgravity::json::appendString(line, request.title);
    if (!request.detail.empty()) {
        line += R"(,"detail":)";
        microgravity::json::appendString(line, request.detail);
    }
    if (request.is_question) {
        line += R"(,"question":true)";
    }
    line += R"(,"options":[)";
    for (std::size_t index = 0; index < request.options.size(); ++index) {
        if (index != 0) line += ',';
        line += R"({"id":)";
        microgravity::json::appendString(line, request.options[index].option_id);
        line += R"(,"name":)";
        microgravity::json::appendString(line, request.options[index].name);
        if (!request.options[index].kind.empty()) {
            line += R"(,"kind":)";
            microgravity::json::appendString(line, request.options[index].kind);
        }
        line += '}';
    }
    line += "]}";
    return line;
}

class ServePermissionBridge {
public:
    microgravity::PermissionDecision waitForAnswer(const microgravity::PermissionRequest& request,
                                                   std::stop_token stop_token,
                                                   const std::function<void(std::string_view)>& emit_line) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock,
                 [this, &stop_token] { return closed_ || !pending_id_.has_value() || stop_token.stop_requested(); });
        if (closed_ || stop_token.stop_requested()) {
            return {.cancelled = true, .option_id = {}};
        }
        pending_id_ = request.request_id;
        decision_.reset();
        lock.unlock();

        emit_line(jsonPermissionRequestEvent(request));

        lock.lock();
        const std::stop_callback wake(stop_token, [this] { cv_.notify_all(); });
        cv_.wait(lock, [this, &stop_token] { return decision_.has_value() || closed_ || stop_token.stop_requested(); });
        microgravity::PermissionDecision result =
            decision_ ? std::move(*decision_) : microgravity::PermissionDecision{.cancelled = true, .option_id = {}};
        pending_id_.reset();
        decision_.reset();
        cv_.notify_all();
        return result;
    }

    bool resolve(const std::string_view request_id, microgravity::PermissionDecision decision) {
        {
            const std::lock_guard lock(mutex_);
            if (!pending_id_ || (!request_id.empty() && *pending_id_ != request_id)) {
                return false;
            }
            decision_ = std::move(decision);
        }
        cv_.notify_all();
        return true;
    }

    void close() {
        {
            const std::lock_guard lock(mutex_);
            closed_ = true;
            if (pending_id_ && !decision_) {
                decision_ = microgravity::PermissionDecision{.cancelled = true, .option_id = {}};
            }
        }
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<std::string> pending_id_;
    std::optional<microgravity::PermissionDecision> decision_;
    bool closed_ = false;
};

int runServe(microgravity::GravityApiConfig config, const bool swarm_enabled, const std::size_t max_workers) {
    std::mutex output;
    const auto write_raw = [&output](const std::string_view line) {
        const std::lock_guard lock(output);
        std::cout << line << '\n' << std::flush;
    };
    const auto print = [&write_raw](const microgravity::GravityEvent& event, const std::string_view id = {}) {
        write_raw(jsonEvent(event, id));
    };

    std::unique_ptr<microgravity::SwarmManager> swarm;
    if (swarm_enabled) {
        auto started = microgravity::SwarmManager::start({
            .base_config = config,
            .max_workers = max_workers,
            .on_worker_event = {},
            .on_state_change = {},
        });
        if (!started) {
            print({.type = microgravity::GravityEventType::Error, .text = "Could not start Swarm: " + started.error()});
            return 1;
        }
        swarm = std::move(*started);
        config.extra_mcp_servers.push_back(swarm->mcpServerConfigFor("coordinator"));
        config.extra_system_prompt = swarm->coordinatorInstructions();
    }

    ServePermissionBridge permissions;
    config.permission_handler = [&permissions, &write_raw](const microgravity::PermissionRequest& request,
                                                           std::stop_token stop_token) {
        return permissions.waitForAnswer(request, std::move(stop_token), write_raw);
    };

    microgravity::GravityEventEmitter events([&print](const microgravity::GravityEvent& event) { print(event); });
    microgravity::GravityApi agent(std::move(config), events);
    if (auto ready = agent.initializeConversation(); !ready) {
        print({.type = microgravity::GravityEventType::Error, .text = std::move(ready.error())});
        return 1;
    }

    std::string conversation = R"({"event":"conversation","id":)";
    microgravity::json::appendString(conversation, agent.conversationId().value_or(""));
    if (const std::string current_model = agent.model(); !current_model.empty()) {
        conversation += R"(,"model":)";
        microgravity::json::appendString(conversation, current_model);
    }
    if (const std::string current_effort = agent.reasoningEffort(); !current_effort.empty()) {
        conversation += R"(,"effort":)";
        microgravity::json::appendString(conversation, current_effort);
    }
    if (const std::string current_mode = agent.mode(); !current_mode.empty()) {
        conversation += R"(,"mode":)";
        microgravity::json::appendString(conversation, current_mode);
    }
    conversation += '}';
    write_raw(conversation);

    std::future<std::expected<microgravity::GravityApiResponse, std::string>> turn;
    for (std::string line; std::getline(std::cin, line);) {
        const auto op = microgravity::json::jsonStringMember(line, "op");
        const auto text = microgravity::json::jsonStringMember(line, "text");
        std::string error;
        if (!op || !text) {
            error = "Invalid command: " + (op ? text.error() : op.error());
        } else if (*op == "interrupt") {
            agent.interrupt();
        } else if (*op == "permission") {
            auto req_id = microgravity::json::nullableJsonStringMember(line, "request_id");
            auto option = microgravity::json::nullableJsonStringMember(line, "option");
            auto cancel = microgravity::json::jsonBoolMember(line, "cancel");
            const bool explicit_cancel = cancel && *cancel && **cancel;
            const std::string chosen_option = (!explicit_cancel && option && *option) ? **option : std::string();
            const bool cancelled = explicit_cancel || chosen_option.empty();
            const std::string_view target_id = (req_id && *req_id) ? std::string_view(**req_id) : std::string_view();
            if (!permissions.resolve(target_id, {.cancelled = cancelled, .option_id = chosen_option})) {
                error = "No matching permission request is pending";
            }
        } else if (*op == "set_model") {
            auto model = microgravity::json::nullableJsonStringMember(line, "model");
            if (!model || !*model || (*model)->empty()) {
                error = R"(Expected {"op":"set_model","model":"..."})";
            } else if (auto changed = agent.setModel(**model); !changed) {
                error = std::move(changed.error());
            }
        } else if (*op == "set_effort") {
            auto effort = microgravity::json::nullableJsonStringMember(line, "effort");
            if (!effort || !*effort || (*effort)->empty()) {
                error = R"(Expected {"op":"set_effort","effort":"..."})";
            } else if (auto changed = agent.setReasoningEffort(**effort); !changed) {
                error = std::move(changed.error());
            }
        } else if (*op == "set_mode") {
            auto mode = microgravity::json::nullableJsonStringMember(line, "mode");
            if (!mode || !*mode || (*mode)->empty()) {
                error = R"(Expected {"op":"set_mode","mode":"..."})";
            } else if (auto changed = agent.setMode(**mode); !changed) {
                error = std::move(changed.error());
            }
        } else if (*op != "send" || text->value_or("").empty()) {
            error = R"(Expected {"op":"send","text":"..."} or {"op":"interrupt"})";
        } else if (agent.turnInProgress()) {
            error = "A turn is already running";
        } else {
            turn = std::async(std::launch::async,
                              [&agent, message = text->value_or("")] { return agent.sendUserMessage(message); });
            while (!agent.turnInProgress() &&
                   turn.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {}
        }
        if (error.empty()) continue;
        const auto id = microgravity::json::findJsonMember(line, "id");
        print({.type = microgravity::GravityEventType::Error, .text = std::move(error)},
              id ? id->value_or(std::string_view()) : std::string_view());
    }
    permissions.close();
    agent.shutdown();
    if (swarm) swarm->shutdown();
    return 0;
}

std::expected<void, std::string> applyEnvironmentDefaults(microgravity::GravityApiConfig& config,
                                                          const AgentRequest& request) {
    if (!request.model_explicit) {
        if (const char* value = std::getenv("MICROGRAVITY_MODEL"); value != nullptr && *value != '\0') {
            config.model = value;
        }
    }
    if (!request.reasoning_effort_explicit) {
        if (const char* value = std::getenv("MICROGRAVITY_EFFORT"); value != nullptr && *value != '\0') {
            auto valid = microgravity::validateEffortValue(value, "MICROGRAVITY_EFFORT");
            if (!valid) return std::unexpected(valid.error());
            config.reasoning_effort = value;
        }
    }
    if (!request.mode_explicit) {
        if (const char* value = std::getenv("MICROGRAVITY_MODE"); value != nullptr && *value != '\0') {
            config.mode = value;
        }
    }
    if (!request.code_mode_explicit) {
        if (const char* value = std::getenv("MICROGRAVITY_CODEMODE"); value != nullptr && *value != '\0') {
            auto parsed = microgravity::parseCodeMode(value, "MICROGRAVITY_CODEMODE");
            if (!parsed) return std::unexpected(parsed.error());
            config.code_mode = *parsed;
        }
    }
    if (const char* value = std::getenv("MICROGRAVITY_AUTO_APPROVE");
        value != nullptr && (std::string_view(value) == "1" || std::string_view(value) == "true")) {
        config.auto_approve_permissions = true;
    }
    return {};
}

int runMcpCodeMode(const std::span<char* const> arguments) {
    microgravity::CodeModeOptions options;
    for (std::size_t idx = 2; idx < arguments.size();) {
        const std::string_view flag(arguments[idx]);
        if (flag == "--cwd") {
            auto value = takeOptionValue(arguments, idx, flag, "a directory path");
            if (!value) return fail(value.error());
            options.root = *value;
        } else if (flag == "--add-dir") {
            auto value = takeOptionValue(arguments, idx, flag, "a directory path");
            if (!value) return fail(value.error());
            options.additional_roots.emplace_back(*value);
        } else if (flag == "--max-ops") {
            auto value = takeOptionValue(arguments, idx, flag, "an operation count");
            if (!value) return fail(value.error());
            const unsigned long parsed = std::strtoul(value->c_str(), nullptr, 10);
            if (parsed == 0 || parsed > 128) return fail("--max-ops must be between 1 and 128");
            options.max_ops = static_cast<std::size_t>(parsed);
        } else if (flag == "--timeout-ms") {
            auto value = takeOptionValue(arguments, idx, flag, "a timeout in milliseconds");
            if (!value) return fail(value.error());
            const long parsed = std::strtol(value->c_str(), nullptr, 10);
            if (parsed < 100 || parsed > 300000) return fail("--timeout-ms must be between 100 and 300000");
            options.max_batch_timeout_ms = parsed;
        } else {
            return fail("Unknown mcp-codemode option: " + std::string(flag));
        }
    }
    return microgravity::runCodeModeMcpServer(options, std::cin, std::cout);
}

int runMcpSwarm(const std::span<char* const> arguments) {
    std::string socket_path;
    std::string member;
    for (std::size_t idx = 2; idx < arguments.size();) {
        const std::string_view flag(arguments[idx]);
        if (flag == "--socket") {
            auto value = takeOptionValue(arguments, idx, flag, "a socket path");
            if (!value) return fail(value.error());
            socket_path = std::move(*value);
        } else if (flag == "--member") {
            auto value = takeOptionValue(arguments, idx, flag, "a member name");
            if (!value) return fail(value.error());
            member = std::move(*value);
        } else {
            return fail("Unknown mcp-swarm option: " + std::string(flag));
        }
    }
    if (socket_path.empty()) return fail("mcp-swarm requires --socket PATH");
    if (member.empty()) return fail("mcp-swarm requires --member NAME");
    return microgravity::runSwarmMcpBridge(socket_path, member, std::cin, std::cout);
}

std::optional<int> runCommand(const std::span<char* const> arguments, const std::string_view executable) {
    if (arguments.size() <= 1) return std::nullopt;
    const std::string_view command(arguments[1]);
    if (command == "mcp-codemode") {
        return runMcpCodeMode(arguments);
    }
    if (command == "mcp-swarm") {
        return runMcpSwarm(arguments);
    }
    if (command == "--help" || command == "-h") {
        printUsage(executable);
        return 0;
    }
    if (command == "login") {
        if (arguments.size() == 2) return runLogin();
        printUsage(executable);
        return 1;
    }
    if (command == "logout") {
        if (arguments.size() == 2) return runLogout();
        printUsage(executable);
        return 1;
    }
    if (command == "models") {
        if (arguments.size() == 2) return runModels();
        printUsage(executable);
        return 1;
    }
    if (command == "list") {
        if (arguments.size() == 2) return listSavedConversations(false);
        if (arguments.size() == 3 && std::string_view(arguments[2]) == "--remote") return listSavedConversations(true);
        printUsage(executable);
        return 1;
    }
    if (command == "show") {
        if (arguments.size() != 3) return fail("show requires one conversation ID");
        return showSavedConversation(arguments[2]);
    }
    return std::nullopt;
}

// Restores local conversation metadata when a local mirror exists; otherwise
// allows resuming a native Antigravity session ID directly via ACP.
std::expected<std::optional<std::filesystem::path>, std::string> prepareResume(AgentRequest& request) {
    const std::optional<std::string>& resume_id = request.resume_id;
    if (!resume_id) return std::optional<std::filesystem::path>{};

    if (resume_id->empty() || resume_id->contains('/') || *resume_id == "." || *resume_id == "..") {
        return std::unexpected("Invalid conversation ID");
    }

    auto path = conversationPath(*resume_id);
    if (!path) {
        // Not stored locally yet: pass the session ID straight to agy acp.
        return std::optional<std::filesystem::path>{};
    }

    auto file = microgravity::ConversationFile::openReadOnly(*path);
    if (!file) return std::unexpected(file.error());
    auto resumed = file->resume();
    if (!resumed) return std::unexpected(resumed.error());
    if (!request.model_explicit && !resumed->metadata.model.empty() && resumed->metadata.model != "default") {
        request.model = std::move(resumed->metadata.model);
    }

    std::error_code error;
    std::filesystem::current_path(resumed->metadata.working_directory, error);
    if (error) {
        return std::unexpected("Could not restore conversation working directory: " + error.message());
    }
    return std::optional<std::filesystem::path>{std::move(*path)};
}

std::expected<microgravity::GravityApiConfig, std::string> configureAgent(
    AgentRequest& request, std::optional<std::filesystem::path> resume_path, const std::string_view executable) {
    microgravity::GravityApiConfig config = baseAcpConfig();
    if (request.sandbox) config.acp_args.emplace_back("--sandbox");
    if (request.dangerously_skip_permissions) config.acp_args.emplace_back("--dangerously-skip-permissions");
    if (!request.agent_name.empty()) {
        config.acp_args.emplace_back("--agent");
        config.acp_args.push_back(request.agent_name);
    }
    for (const std::string& dir : request.add_dirs) {
        config.acp_args.emplace_back("--add-dir");
        config.acp_args.push_back(dir);
    }
    config.additional_directories = std::move(request.add_dirs);
    config.model = std::move(request.model);
    config.reasoning_effort = std::move(request.reasoning_effort);
    config.mode = std::move(request.mode);
    config.code_mode = request.code_mode;
    config.code_mode_command = microgravity::selfExecutablePath(executable);
    if (!request.auth_method.empty()) config.auth_method = std::move(request.auth_method);
    config.auto_approve_permissions = request.yolo;
    config.resume_session_id = request.resume_id;
    config.resume_conversation = std::move(resume_path);

    if (auto env_ok = applyEnvironmentDefaults(config, request); !env_ok) {
        return std::unexpected(env_ok.error());
    }
    if (auto instructions = microgravity::loadGlobalInstructions()) {
        config.system_prompt_append = std::move(*instructions);
    } else {
        std::cerr << "Warning: " << instructions.error() << '\n';
    }
    return config;
}

int runAgent(const std::span<char* const> arguments, const std::string_view executable) {
    auto request = parseAgentRequest(arguments);
    if (!request) {
        std::cerr << request.error() << '\n';
        printUsage(executable);
        return 1;
    }

    auto resume_path = prepareResume(*request);
    if (!resume_path) return fail(resume_path.error());

    auto config = configureAgent(*request, std::move(*resume_path), executable);
    if (!config) return fail(config.error());

    if (request->serve) {
        return runServe(std::move(*config), request->swarm, request->max_workers);
    }
    const bool interactive_tty = ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
    const bool interactive_swarm_prompt = request->swarm && interactive_tty && !request->headless_prompt;
    if (const std::optional<std::string>& prompt = request->prompt; prompt && !interactive_swarm_prompt) {
        return runPrompt(std::move(*config), *prompt, request->swarm, request->max_workers);
    }

    auto commands = microgravity::makeBuiltinSlashCommands();
    if (!commands) return fail(commands.error());
    auto result = microgravity::runInteractive(std::move(*config), *commands,
                                               microgravity::UiOptions{
                                                   .start_swarm = request->swarm,
                                                   .max_workers = request->max_workers,
                                                   .initial_prompt = std::move(request->prompt),
                                               });
    if (!result) return fail(result.error());
    return 0;
}

}  // namespace

int main(const int argc, char* argv[]) {
    const std::span<char* const> arguments(argv, static_cast<std::size_t>(argc));
    const std::string_view executable = arguments.empty() ? std::string_view("microgravity") : arguments.front();
    if (const std::optional<int> status = runCommand(arguments, executable)) {
        return *status;
    }
    return runAgent(arguments, executable);
}
