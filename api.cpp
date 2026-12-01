// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "api.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <expected>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "acp-client.h"
#include "codemode.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "json.h"
#include "response-item.h"

namespace microgravity {

namespace {

constexpr int auth_required_code = -32000;
constexpr int method_not_found_code = -32601;
constexpr std::size_t maximum_instructions_bytes = std::size_t{32} * 1024;
constexpr std::size_t maximum_tool_output_bytes = std::size_t{64} * 1024;
constexpr std::size_t maximum_warning_bytes = 512;
constexpr std::string_view interrupted_message = "Antigravity turn was interrupted";
constexpr std::string_view security_warning_meta_key = "agy.security.warning";

constexpr auto known_effort_values = std::to_array<std::string_view>({
    "none",
    "minimal",
    "low",
    "medium",
    "high",
    "xhigh",
    "max",
});

std::string toLowerAscii(const std::string_view text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const char ch : text) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lowered;
}

std::string effortValueList() {
    std::string list;
    for (const std::string_view value : known_effort_values) {
        if (!list.empty()) list += ", ";
        list += value;
    }
    return list;
}

std::string makeUuid() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (unsigned char& byte : bytes) {
        byte = static_cast<unsigned char>(random());
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3fU) | 0x80U);

    constexpr std::string_view hex = "0123456789abcdef";
    std::string uuid;
    uuid.reserve(36);
    std::size_t index = 0;
    for (const unsigned char byte : bytes) {
        if (index == 4 || index == 6 || index == 8 || index == 10) {
            uuid += '-';
        }
        uuid += hex[byte >> 4U];
        uuid += hex[byte & 0x0fU];
        ++index;
    }
    return uuid;
}

std::string currentTimestamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    (void)gmtime_r(&now, &utc);
    std::array<char, 32> buffer{};
    const std::size_t written = std::strftime(buffer.data(), buffer.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buffer.data(), written);
}

std::string boundText(const std::string_view text, const std::size_t limit) {
    if (text.size() <= limit) {
        return std::string(text);
    }
    return std::string(text.substr(0, limit)) + "\n[truncated]";
}

std::string resolveWorkingDirectory(const std::string& configured) {
    if (!configured.empty()) return configured;
    std::error_code error;
    const std::filesystem::path cwd = std::filesystem::current_path(error);
    return error ? std::string(".") : cwd.string();
}

std::string formatRpcError(const std::string_view context, const AcpRpcError& error) {
    std::string text;
    if (!context.empty()) {
        text.append(context).append(": ");
    }
    text += error.message;
    if (!error.data.empty() && error.data != "{}") {
        auto detail = json::nullableJsonStringMember(error.data, "details");
        if (!detail || !*detail) detail = json::nullableJsonStringMember(error.data, "message");
        if (detail && *detail && !(*detail)->empty()) {
            text += " (" + **detail + ")";
        }
    }
    return text;
}

constexpr std::string_view initializeParamsJson() {
    return R"({"protocolVersion":1,"clientCapabilities":{"fs":{"readTextFile":false,"writeTextFile":false},"terminal":false},"clientInfo":{"name":"microgravity","title":"MicroGravity","version":"0.1.0"}})";
}

std::optional<std::string> firstStringField(const std::string_view object,
                                            std::initializer_list<std::string_view> keys) {
    for (const std::string_view key : keys) {
        auto found = json::nullableJsonStringMember(object, key);
        if (found && *found && !(*found)->empty()) {
            return std::move(*found);
        }
    }
    return std::nullopt;
}

std::string extractContentBlockText(const std::string_view block) {
    auto type = json::nullableJsonStringMember(block, "type");
    if (!type || !*type) return {};
    if (**type == "text") {
        auto text = json::nullableJsonStringMember(block, "text");
        return (text && *text) ? std::move(**text) : std::string();
    }
    if (**type == "resource") {
        auto resource = json::findJsonMember(block, "resource");
        if (resource && *resource) {
            auto text = json::nullableJsonStringMember(**resource, "text");
            if (text && *text) return std::move(**text);
            auto uri = json::nullableJsonStringMember(**resource, "uri");
            if (uri && *uri) return "[resource: " + **uri + "]";
        }
        return {};
    }
    if (**type == "resource_link") {
        auto title = firstStringField(block, {"title", "name", "uri"});
        auto uri = json::nullableJsonStringMember(block, "uri");
        if (title && uri && *uri && *title != **uri) {
            return *title + "\n" + **uri;
        }
        return title.value_or(std::string());
    }
    if (**type == "image") {
        auto mime = json::nullableJsonStringMember(block, "mimeType");
        return "[image" + (mime && *mime ? " (" + **mime + ")" : std::string()) + "]";
    }
    return {};
}

std::string extractToolCommand(const std::string_view raw_input, const std::string_view raw_output) {
    if (!raw_input.empty() && raw_input.front() == '{') {
        if (auto cmd = firstStringField(raw_input, {"CommandLine", "command_line", "commandLine", "command", "cmd"})) {
            return *cmd;
        }
    }
    if (!raw_output.empty() && raw_output.front() == '{') {
        if (auto cmd = firstStringField(raw_output, {"commandLine", "command_line", "command"})) {
            return *cmd;
        }
    }
    return {};
}

std::string makeCommandJson(const std::string_view command) {
    std::string out = R"({"command":)";
    json::appendJsonString(out, command);
    out += '}';
    return out;
}

std::string extractRawOutputText(const std::string_view raw_output) {
    if (raw_output.empty() || raw_output == "null") return {};
    if (raw_output.front() == '"') {
        auto decoded = json::string(raw_output);
        return decoded ? boundText(*decoded, maximum_tool_output_bytes) : std::string();
    }
    if (raw_output.front() == '{') {
        if (auto text = firstStringField(
                raw_output, {"combinedOutput", "combined_output", "formatted_output", "formattedOutput", "output",
                             "stdout", "stderr", "error", "message", "content"})) {
            return boundText(*text, maximum_tool_output_bytes);
        }
        return boundText(raw_output, maximum_tool_output_bytes);
    }
    return boundText(raw_output, maximum_tool_output_bytes);
}

struct ExtractedToolContent {
    std::string text;
    std::shared_ptr<const EditResult> edit;
};

ExtractedToolContent extractToolContent(const std::string_view content_array_json) {
    ExtractedToolContent extracted;
    auto elements = json::jsonArrayElements(content_array_json);
    if (!elements) return extracted;

    for (const std::string_view entry : *elements) {
        auto type = json::nullableJsonStringMember(entry, "type");
        if (!type || !*type) continue;
        if (**type == "content") {
            auto inner = json::findJsonMember(entry, "content");
            if (inner && *inner) {
                const std::string piece = extractContentBlockText(**inner);
                if (!piece.empty()) {
                    if (!extracted.text.empty()) extracted.text += '\n';
                    extracted.text += piece;
                }
            }
        } else if (**type == "diff") {
            auto path = json::nullableJsonStringMember(entry, "path");
            auto new_text = json::nullableJsonStringMember(entry, "newText");
            auto old_text = json::nullableJsonStringMember(entry, "oldText");
            if (path && *path && new_text && *new_text) {
                const std::string old_str = (old_text && *old_text) ? **old_text : std::string();
                EditResult diff = diffEditResult(**path, old_str, **new_text);
                if (!diff.hunks.empty()) {
                    extracted.edit = std::make_shared<EditResult>(std::move(diff));
                }
                if (extracted.text.empty()) {
                    extracted.text = "Edited " + **path;
                }
            }
        }
    }
    if (extracted.text.size() > maximum_tool_output_bytes) {
        extracted.text = boundText(extracted.text, maximum_tool_output_bytes);
    }
    return extracted;
}

std::vector<ConfigChoice> parseSelectOptions(const std::string_view options_json) {
    std::vector<ConfigChoice> choices;
    auto elements = json::jsonArrayElements(options_json);
    if (!elements) return choices;

    const auto append_option = [&choices](const std::string_view entry) {
        auto value = json::nullableJsonStringMember(entry, "value");
        if (!value || !*value) return;
        auto name = json::nullableJsonStringMember(entry, "name");
        auto description = json::nullableJsonStringMember(entry, "description");
        choices.push_back({
            .value = std::move(**value),
            .label = (name && *name && !(*name)->empty()) ? std::move(**name) : std::string(),
            .description = (description && *description) ? std::move(**description) : std::string(),
        });
        if (choices.back().label.empty()) {
            choices.back().label = choices.back().value;
        }
    };

    for (const std::string_view entry : *elements) {
        auto value = json::findJsonMember(entry, "value");
        if (value && *value && **value != "null") {
            append_option(entry);
            continue;
        }
        auto nested = json::findJsonMember(entry, "options");
        if (nested && *nested && **nested != "null") {
            auto group_entries = json::jsonArrayElements(**nested);
            if (!group_entries) continue;
            for (const std::string_view sub : *group_entries) {
                append_option(sub);
            }
        }
    }
    return choices;
}

std::optional<std::string> matchChoiceValue(const std::vector<ConfigChoice>& choices, const std::string_view input) {
    for (const ConfigChoice& choice : choices) {
        if (choice.value == input) return choice.value;
    }
    const std::string lowered = toLowerAscii(input);
    for (const ConfigChoice& choice : choices) {
        if (toLowerAscii(choice.value) == lowered || toLowerAscii(choice.label) == lowered) {
            return choice.value;
        }
    }
    if (lowered == "xhigh" || lowered == "extra" || lowered == "extra-high" || lowered == "extra_high") {
        for (const ConfigChoice& choice : choices) {
            const std::string val = toLowerAscii(choice.value);
            const std::string lbl = toLowerAscii(choice.label);
            if (val == "xhigh" || val == "extra-high" || val == "extra_high" || val == "extra" || lbl == "extra" ||
                lbl == "extra high") {
                return choice.value;
            }
        }
    }
    return std::nullopt;
}

std::string formatChoiceList(const std::vector<ConfigChoice>& choices) {
    std::string list;
    for (const ConfigChoice& choice : choices) {
        if (!list.empty()) list += ", ";
        list += choice.value;
    }
    return list;
}

std::string extractSecurityWarning(const std::string_view option_json) {
    auto meta = json::findJsonMember(option_json, "_meta");
    if (!meta || !*meta || **meta == "null") return {};
    auto warning = json::findJsonMember(**meta, security_warning_meta_key);
    if (!warning || !*warning || **warning == "null") return {};
    auto text = firstStringField(**warning, {"message", "title"});
    if (!text) return {};
    return boundText(*text, maximum_warning_bytes);
}

std::string permissionOutcomeSelected(const std::string_view option_id) {
    std::string response = R"({"outcome":{"outcome":"selected","optionId":)";
    json::appendJsonString(response, option_id);
    response += "}}";
    return response;
}

constexpr std::string_view permissionOutcomeCancelled() { return R"({"outcome":{"outcome":"cancelled"}})"; }

std::string labelForChoice(const std::vector<ConfigChoice>& choices, const std::string_view value) {
    for (const ConfigChoice& choice : choices) {
        if (choice.value == value && !choice.label.empty()) {
            return choice.label;
        }
    }
    return std::string(value);
}

}  // namespace

std::span<const std::string_view> knownEffortValues() noexcept { return known_effort_values; }

std::expected<void, std::string> validateEffortValue(const std::string_view effort, const std::string_view source) {
    if (effort.empty()) {
        return std::unexpected(std::string(source) +
                               " requires an effort value (expected one of: " + effortValueList() + ")");
    }
    const std::string lowered = toLowerAscii(effort);
    if (std::ranges::find(known_effort_values, lowered) == known_effort_values.end()) {
        return std::unexpected(std::string(source) + ": unsupported reasoning effort '" + std::string(effort) +
                               "' (expected one of: " + effortValueList() + ")");
    }
    return {};
}

std::expected<std::string, std::string> loadGlobalInstructions() {
    auto home = homeDirectory();
    if (!home) return std::string();

    for (const std::string_view filename : {"AGENTS.override.md", "AGENTS.md"}) {
        const std::filesystem::path path = *home / filename;
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) continue;
        std::ifstream input(path, std::ios::binary);
        if (!input) return std::unexpected("Could not read instructions file '" + path.string() + "'");
        std::string content(maximum_instructions_bytes, '\0');
        input.read(content.data(), static_cast<std::streamsize>(content.size()));
        content.resize(static_cast<std::size_t>(input.gcount()));
        return content;
    }
    return std::string();
}

std::expected<std::vector<RemoteSessionSummary>, std::string> listRemoteSessions(const GravityApiConfig& config) {
    const AcpProcessConfig proc{
        .command = config.acp_command,
        .args = config.acp_args,
        .working_directory = resolveWorkingDirectory(config.working_directory),
    };
    auto client = AcpClient::start(proc, {});
    if (!client) return std::unexpected(client.error());

    const auto timeout = std::chrono::seconds(std::max<long>(5, config.request_timeout_seconds));
    auto init = (*client)->request("initialize", initializeParamsJson(), timeout);
    if (!init) return std::unexpected(formatRpcError("ACP initialize failed", init.error()));

    bool supports_list = false;
    if (auto caps = json::findJsonMember(*init, "agentCapabilities"); caps && *caps) {
        if (auto sc = json::findJsonMember(**caps, "sessionCapabilities"); sc && *sc && **sc != "null") {
            auto list = json::findJsonMember(**sc, "list");
            supports_list = list && *list && **list != "null";
        }
    }
    if (!supports_list) {
        return std::unexpected("ACP agent does not advertise session/list support");
    }

    if (!config.auth_method.empty()) {
        std::string auth_params = R"({"methodId":)";
        json::appendJsonString(auth_params, config.auth_method);
        auth_params += '}';
        auto auth = (*client)->request("authenticate", auth_params, timeout);
        if (!auth) return std::unexpected(formatRpcError("ACP authenticate failed", auth.error()));
    }

    std::string list_params = R"({"cwd":)";
    json::appendJsonString(list_params, proc.working_directory);
    list_params += '}';
    auto response = (*client)->request("session/list", list_params, timeout);
    if (!response) {
        if (response.error().code == auth_required_code) {
            return std::unexpected("Not logged in to Antigravity. Run 'microgravity login' first.");
        }
        return std::unexpected(formatRpcError("session/list failed", response.error()));
    }

    std::vector<RemoteSessionSummary> sessions;
    auto list_member = json::findJsonMember(*response, "sessions");
    if (!list_member || !*list_member || **list_member == "null") return sessions;
    auto elements = json::jsonArrayElements(**list_member);
    if (!elements) return std::unexpected(elements.error());

    for (const std::string_view entry : *elements) {
        auto id = json::nullableJsonStringMember(entry, "sessionId");
        if (!id || !*id) continue;
        auto cwd = json::nullableJsonStringMember(entry, "cwd");
        auto title = json::nullableJsonStringMember(entry, "title");
        auto updated = json::nullableJsonStringMember(entry, "updatedAt");
        sessions.push_back({
            .session_id = std::move(**id),
            .cwd = (cwd && *cwd) ? std::move(**cwd) : std::string(),
            .title = (title && *title) ? std::move(**title) : std::string(),
            .updated_at = (updated && *updated) ? std::move(**updated) : std::string(),
        });
    }
    return sessions;
}

std::expected<void, std::string> logoutAntigravity(const GravityApiConfig& config) {
    const AcpProcessConfig proc{
        .command = config.acp_command,
        .args = config.acp_args,
        .working_directory = resolveWorkingDirectory(config.working_directory),
    };
    auto client = AcpClient::start(proc, {});
    if (!client) return std::unexpected(client.error());

    const auto timeout = std::chrono::seconds(std::max<long>(5, config.request_timeout_seconds));
    auto init = (*client)->request("initialize", initializeParamsJson(), timeout);
    if (!init) return std::unexpected(formatRpcError("ACP initialize failed", init.error()));

    auto result = (*client)->request("logout", "{}", timeout);
    if (!result && result.error().code == method_not_found_code) {
        result = (*client)->request("auth/logout", "{}", timeout);
    }
    if (!result) return std::unexpected(formatRpcError("ACP logout failed", result.error()));
    return {};
}

GravityApi::GravityApi(GravityApiConfig config) : config_(std::move(config)) {}

GravityApi::GravityApi(GravityApiConfig config, GravityEventEmitter& events)
    : config_(std::move(config)), events_(&events) {}

GravityApi::~GravityApi() { shutdown(); }

void GravityApi::emitEvent(const GravityEvent& event) const noexcept {
    if (events_ != nullptr) {
        events_->emit(event);
    }
}

std::expected<void, std::string> GravityApi::ensureConnected() {
    {
        const std::lock_guard lock(state_mutex_);
        if (client_ && !client_->isClosed()) {
            return {};
        }
    }

    const AcpProcessConfig proc{
        .command = config_.acp_command,
        .args = config_.acp_args,
        .working_directory = resolveWorkingDirectory(config_.working_directory),
    };
    AcpCallbacks callbacks{
        .on_notification = [this](const std::string_view method,
                                  const std::string_view params) { handleNotification(method, params); },
        .on_request = [this](
                          const AcpIncomingRequest& request,
                          std::stop_token stop_token) { return handleIncomingRequest(request, std::move(stop_token)); },
        .on_stderr = {},
    };

    auto started = AcpClient::start(proc, std::move(callbacks));
    if (!started) {
        return std::unexpected(started.error());
    }
    std::shared_ptr<AcpClient> client(std::move(*started));

    const auto timeout = std::chrono::seconds(std::max<long>(5, config_.request_timeout_seconds));
    auto init = client->request("initialize", initializeParamsJson(), timeout);
    if (!init) {
        client->close();
        return std::unexpected(formatRpcError("Could not initialize Antigravity ACP server", init.error()));
    }

    AgentCapabilities caps;
    if (auto agent_caps = json::findJsonMember(*init, "agentCapabilities"); agent_caps && *agent_caps) {
        if (auto load = json::jsonBoolMember(**agent_caps, "loadSession"); load && *load) {
            caps.load_session = **load;
        }
        if (auto sc = json::findJsonMember(**agent_caps, "sessionCapabilities"); sc && *sc && **sc != "null") {
            const auto has_cap = [&](const std::string_view key) {
                auto found = json::findJsonMember(**sc, key);
                return found && *found && **found != "null";
            };
            caps.resume_session = has_cap("resume");
            caps.close_session = has_cap("close");
            caps.list_sessions = has_cap("list");
            caps.additional_directories = has_cap("additionalDirectories");
            if (has_cap("load")) caps.load_session = true;
        }
        if (auto auth = json::findJsonMember(**agent_caps, "auth"); auth && *auth && **auth != "null") {
            auto logout_cap = json::findJsonMember(**auth, "logout");
            caps.logout = logout_cap && *logout_cap && **logout_cap != "null";
        }
        if (auto meta = json::findJsonMember(**agent_caps, "_meta"); meta && *meta && **meta != "null") {
            if (auto agy = json::findJsonMember(**meta, "antigravity"); agy && *agy && **agy != "null") {
                if (auto sp = json::findJsonMember(**agy, "systemPrompt"); sp && *sp && **sp != "null") {
                    auto append = json::jsonBoolMember(**sp, "append");
                    caps.system_prompt_append = append && *append && **append;
                }
            }
        }
    }

    std::string name = "Antigravity ACP";
    std::string version;
    if (auto info = json::findJsonMember(*init, "agentInfo"); info && *info && **info != "null") {
        if (auto n = json::nullableJsonStringMember(**info, "name"); n && *n) name = std::move(**n);
        if (auto v = json::nullableJsonStringMember(**info, "version"); v && *v) version = std::move(**v);
    }

    if (!config_.auth_method.empty()) {
        std::string auth_params = R"({"methodId":)";
        json::appendJsonString(auth_params, config_.auth_method);
        auth_params += '}';
        auto auth = client->request("authenticate", auth_params, timeout);
        if (!auth) {
            client->close();
            return std::unexpected(formatRpcError("Antigravity authentication failed", auth.error()));
        }
    }

    {
        const std::lock_guard lock(state_mutex_);
        client_ = std::move(client);
        capabilities_ = caps;
        agent_name_ = std::move(name);
        agent_version_ = std::move(version);
    }
    return {};
}

std::string GravityApi::buildSessionSetupParams(const std::optional<std::string_view> resume_id) const {
    const std::string cwd = resolveWorkingDirectory(config_.working_directory);
    std::string params = "{";
    if (resume_id) {
        params += R"("sessionId":)";
        json::appendJsonString(params, *resume_id);
        params += ',';
    }
    params += R"("cwd":)";
    json::appendJsonString(params, cwd);

    params += R"(,"mcpServers":[)";
    bool first_mcp = true;
    const auto append_mcp = [&](const std::string_view name, const std::string_view command,
                                const std::vector<std::string>& args) {
        if (!first_mcp) params += ',';
        first_mcp = false;
        params += R"({"name":)";
        json::appendJsonString(params, name);
        params += R"(,"command":)";
        json::appendJsonString(params, command);
        params += R"(,"args":[)";
        for (std::size_t idx = 0; idx < args.size(); ++idx) {
            if (idx != 0) params += ',';
            json::appendJsonString(params, args[idx]);
        }
        params += R"(],"env":[]})";
    };
    if (config_.code_mode != CodeMode::Off) {
        const std::string command =
            config_.code_mode_command.empty() ? selfExecutablePath() : config_.code_mode_command;
        std::vector<std::string> args = {"mcp-codemode", "--cwd", cwd};
        for (const std::string& extra : config_.additional_directories) {
            args.emplace_back("--add-dir");
            args.push_back(extra);
        }
        append_mcp("codemode", command, args);
    }
    for (const McpStdioServerConfig& server : config_.extra_mcp_servers) {
        if (server.name.empty() || server.command.empty()) continue;
        append_mcp(server.name, server.command, server.args);
    }
    params += ']';

    AgentCapabilities caps;
    {
        const std::lock_guard lock(state_mutex_);
        caps = capabilities_;
    }

    if (caps.additional_directories && !config_.additional_directories.empty()) {
        params += R"(,"additionalDirectories":[)";
        for (std::size_t index = 0; index < config_.additional_directories.size(); ++index) {
            if (index != 0) params += ',';
            json::appendJsonString(params, config_.additional_directories[index]);
        }
        params += ']';
    }

    std::string combined_append = config_.system_prompt_append;
    const auto append_block = [&](const std::string_view block) {
        if (block.empty()) return;
        while (!combined_append.empty() && (combined_append.back() == '\n' || combined_append.back() == '\r')) {
            combined_append.pop_back();
        }
        if (!combined_append.empty()) combined_append += "\n\n";
        combined_append += block;
    };
    append_block(codeModeInstructions(config_.code_mode));
    append_block(config_.extra_system_prompt);

    const bool send_prompt = caps.system_prompt_append && !combined_append.empty();
    const bool send_disabled = config_.code_mode == CodeMode::Strict;
    if (send_prompt || send_disabled) {
        params += R"(,"_meta":{"antigravity":{)";
        bool first_meta = true;
        if (send_disabled) {
            params += R"("disabledTools":["edit_file","write_file","run_command"])";
            first_meta = false;
        }
        if (send_prompt) {
            if (!first_meta) params += ',';
            params += R"("systemPrompt":{"append":)";
            json::appendJsonString(params, combined_append);
            params += '}';
        }
        params += "}}";
    }
    params += '}';
    return params;
}

void GravityApi::parseConfigOptionsArray(const std::string_view array_json) {
    auto elements = json::jsonArrayElements(array_json);
    if (!elements) return;

    const std::lock_guard lock(state_mutex_);
    bool saw_effort = false;
    for (const std::string_view option : *elements) {
        auto id = firstStringField(option, {"id", "configId"});
        if (!id) continue;
        auto category = json::nullableJsonStringMember(option, "category");
        auto type = json::nullableJsonStringMember(option, "type");
        if (type && *type && **type != "select") continue;

        auto current_value = json::nullableJsonStringMember(option, "currentValue");
        auto options_member = json::findJsonMember(option, "options");
        std::vector<ConfigChoice> choices;
        if (options_member && *options_member && **options_member != "null") {
            choices = parseSelectOptions(**options_member);
        }

        const std::string cat = (category && *category) ? **category : std::string();
        if (cat == "model" || *id == "model") {
            model_config_id_ = *id;
            has_model_config_option_ = true;
            if (!choices.empty()) models_ = std::move(choices);
            if (current_value && *current_value) {
                active_model_ = **current_value;
                active_model_label_ = labelForChoice(models_, active_model_);
            }
        } else if (cat == "thought_level" || *id == "thought_level" || *id == "reasoning") {
            saw_effort = true;
            effort_config_id_ = *id;
            efforts_ = std::move(choices);
            if (current_value && *current_value) {
                active_effort_ = **current_value;
            }
        } else if (cat == "mode" || *id == "mode") {
            mode_config_id_ = *id;
            has_mode_config_option_ = true;
            if (!choices.empty()) modes_ = std::move(choices);
            if (current_value && *current_value) {
                active_mode_ = **current_value;
            }
        }
    }
    if (!saw_effort) {
        // Switching to a model without configurable thinking clears the option.
        effort_config_id_.clear();
        efforts_.clear();
        active_effort_.clear();
    }
}

void GravityApi::parseSessionSetupResponse(const std::string_view response_json) {
    if (auto config_options = json::findJsonMember(response_json, "configOptions");
        config_options && *config_options && **config_options != "null") {
        parseConfigOptionsArray(**config_options);
    }

    const std::lock_guard lock(state_mutex_);
    if (models_.empty()) {
        if (auto models_obj = json::findJsonMember(response_json, "models");
            models_obj && *models_obj && **models_obj != "null") {
            if (auto current = json::nullableJsonStringMember(**models_obj, "currentModelId"); current && *current) {
                active_model_ = **current;
            }
            if (auto avail = json::findJsonMember(**models_obj, "availableModels");
                avail && *avail && **avail != "null") {
                if (auto entries = json::jsonArrayElements(**avail)) {
                    for (const std::string_view entry : *entries) {
                        auto id = json::nullableJsonStringMember(entry, "modelId");
                        if (!id || !*id) continue;
                        auto name = json::nullableJsonStringMember(entry, "name");
                        models_.push_back({
                            .value = **id,
                            .label = (name && *name && !(*name)->empty()) ? **name : **id,
                            .description = {},
                        });
                    }
                }
            }
            active_model_label_ = labelForChoice(models_, active_model_);
        }
    }

    if (modes_.empty()) {
        if (auto modes_obj = json::findJsonMember(response_json, "modes");
            modes_obj && *modes_obj && **modes_obj != "null") {
            if (auto current = json::nullableJsonStringMember(**modes_obj, "currentModeId"); current && *current) {
                active_mode_ = **current;
            }
            if (auto avail = json::findJsonMember(**modes_obj, "availableModes");
                avail && *avail && **avail != "null") {
                if (auto entries = json::jsonArrayElements(**avail)) {
                    for (const std::string_view entry : *entries) {
                        auto id = json::nullableJsonStringMember(entry, "id");
                        if (!id || !*id) continue;
                        auto name = json::nullableJsonStringMember(entry, "name");
                        auto desc = json::nullableJsonStringMember(entry, "description");
                        modes_.push_back({
                            .value = **id,
                            .label = (name && *name && !(*name)->empty()) ? **name : **id,
                            .description = (desc && *desc) ? **desc : std::string(),
                        });
                    }
                }
            }
        }
    }
}

std::expected<void, std::string> GravityApi::openOrResumeSession(const bool allow_auth_retry) {
    std::shared_ptr<AcpClient> client;
    AgentCapabilities caps;
    {
        const std::lock_guard lock(state_mutex_);
        client = client_;
        caps = capabilities_;
    }
    if (!client) return std::unexpected("ACP client is not connected");

    const auto timeout = std::chrono::seconds(std::max<long>(10, config_.request_timeout_seconds));
    std::string method = "session/new";
    std::optional<std::string_view> resume_id;
    if (config_.resume_session_id && !config_.resume_session_id->empty()) {
        resume_id = *config_.resume_session_id;
        if (caps.resume_session) {
            method = "session/resume";
        } else if (caps.load_session) {
            method = "session/load";
        } else {
            return std::unexpected("ACP agent does not advertise session/resume or session/load support");
        }
    }

    const std::string params = buildSessionSetupParams(resume_id);
    auto response = client->request(method, params, timeout);
    if (!response) {
        if (allow_auth_retry && response.error().code == auth_required_code) {
            const char* api_key = std::getenv("GEMINI_API_KEY");
            if (config_.auth_method.empty() && api_key != nullptr && *api_key != '\0') {
                const auto auth = client->request("authenticate", R"({"methodId":"gemini-api-key"})", timeout);
                if (auth) {
                    return openOrResumeSession(false);
                }
            }
            return std::unexpected(
                "Not logged in to Antigravity. Run 'microgravity login' (or set GEMINI_API_KEY) first.");
        }
        return std::unexpected(formatRpcError("ACP " + method + " failed", response.error()));
    }

    std::string resolved_session_id;
    if (resume_id) {
        resolved_session_id = std::string(*resume_id);
    } else {
        auto id = json::requiredJsonString(*response, "sessionId");
        if (!id) return std::unexpected("ACP session/new returned no sessionId");
        resolved_session_id = std::move(*id);
    }

    {
        const std::lock_guard lock(state_mutex_);
        session_id_ = std::move(resolved_session_id);
    }
    parseSessionSetupResponse(*response);
    return {};
}

std::expected<void, std::string> GravityApi::setConfigOptionInternal(const std::string_view config_id,
                                                                     const std::string_view value) {
    std::shared_ptr<AcpClient> client;
    std::string session_id;
    {
        const std::lock_guard lock(state_mutex_);
        client = client_;
        session_id = session_id_;
    }
    if (!client || session_id.empty()) {
        return std::unexpected("Antigravity session is not initialized");
    }

    std::string params = R"({"sessionId":)";
    json::appendJsonString(params, session_id);
    params += R"(,"configId":)";
    json::appendJsonString(params, config_id);
    params += R"(,"value":)";
    json::appendJsonString(params, value);
    params += '}';

    const auto timeout = std::chrono::seconds(std::max<long>(5, config_.request_timeout_seconds));
    auto response = client->request("session/set_config_option", params, timeout);
    if (!response) {
        return std::unexpected(formatRpcError("session/set_config_option failed", response.error()));
    }
    if (auto config_options = json::findJsonMember(*response, "configOptions");
        config_options && *config_options && **config_options != "null") {
        parseConfigOptionsArray(**config_options);
    }
    return {};
}

std::expected<void, std::string> GravityApi::applyStartupOptions() {
    if (!config_.model.empty()) {
        auto applied = setModel(config_.model);
        if (!applied) return applied;
    }
    if (!config_.reasoning_effort.empty()) {
        auto applied = setReasoningEffort(config_.reasoning_effort);
        if (!applied) return applied;
    }
    if (!config_.mode.empty()) {
        auto applied = setMode(config_.mode);
        if (!applied) return applied;
    }
    return {};
}

std::expected<void, std::string> GravityApi::openLocalConversation(const bool resumed_existing) {
    if (!config_.persist_conversation) {
        return {};
    }

    if (resumed_existing && config_.resume_conversation) {
        auto opened = ConversationFile::open(*config_.resume_conversation);
        if (!opened) return std::unexpected(opened.error());
        auto resumed = opened->resume();
        if (!resumed) return std::unexpected(resumed.error());
        next_turn_number_ = resumed->next_turn_number;
        const std::string current_model = model();
        if (!current_model.empty() && current_model != resumed->metadata.model) {
            auto saved = opened->appendModel(current_model);
            if (!saved) return std::unexpected(saved.error());
        }
        conversation_file_.emplace(std::move(*opened));
        return {};
    }

    auto directory = conversationDirectory();
    if (!directory) return std::unexpected(directory.error());

    std::string sid;
    std::string current_model;
    {
        const std::lock_guard lock(state_mutex_);
        sid = session_id_;
        current_model = active_model_.empty() ? std::string("default") : active_model_;
    }

    const std::filesystem::path existing_path = *directory / (sid + ".jsonl");
    std::error_code fs_err;
    if (std::filesystem::is_regular_file(existing_path, fs_err)) {
        auto opened = ConversationFile::open(existing_path);
        if (!opened) return std::unexpected(opened.error());
        auto resumed = opened->resume();
        if (!resumed) return std::unexpected(resumed.error());
        next_turn_number_ = resumed->next_turn_number;
        conversation_file_.emplace(std::move(*opened));
        return {};
    }

    const ConversationMetadata metadata{
        .version = 1,
        .id = sid,
        .created_at = currentTimestamp(),
        .working_directory = resolveWorkingDirectory(config_.working_directory),
        .model = current_model,
    };
    auto created = ConversationFile::create(*directory, metadata);
    if (!created) return std::unexpected(created.error());
    next_turn_number_ = 1;
    conversation_file_.emplace(std::move(*created));
    return {};
}

std::expected<void, std::string> GravityApi::initializeConversation() {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot initialize while a turn is running");
        if (shutdown_requested_) return std::unexpected("Antigravity session is shutting down");
    }
    if (conversation_initialized_) {
        return {};
    }

    if (auto connected = ensureConnected(); !connected) {
        return connected;
    }
    const bool resumed = config_.resume_session_id.has_value() && !config_.resume_session_id->empty();
    if (auto opened = openOrResumeSession(true); !opened) {
        return opened;
    }
    if (auto applied = applyStartupOptions(); !applied) {
        return applied;
    }
    if (auto local = openLocalConversation(resumed); !local) {
        return local;
    }
    conversation_initialized_ = true;
    return {};
}

void GravityApi::handleNotification(const std::string_view method, const std::string_view params_json) {
    if (method != "session/update") {
        return;
    }

    auto notif_session = json::nullableJsonStringMember(params_json, "sessionId");
    {
        const std::lock_guard lock(state_mutex_);
        if (notif_session && *notif_session && !session_id_.empty() && **notif_session != session_id_) {
            return;
        }
    }

    auto update = json::findJsonMember(params_json, "update");
    if (!update || !*update || **update == "null") {
        return;
    }
    handleSessionUpdate(**update);
}

void GravityApi::handleSessionUpdate(const std::string_view update_json) {
    auto kind = json::nullableJsonStringMember(update_json, "sessionUpdate");
    if (!kind || !*kind) return;

    if (**kind == "agent_message_chunk") {
        auto content = json::findJsonMember(update_json, "content");
        if (!content || !*content) return;
        std::string text = extractContentBlockText(**content);
        if (text.empty()) return;

        std::string turn_id;
        {
            const std::lock_guard lock(active_turn_mutex_);
            if (active_turn_) {
                turn_id = active_turn_->turn_id;
                active_turn_->assistant_text += text;
            }
        }
        emitEvent({
            .type = GravityEventType::TextDelta,
            .turn_id = std::move(turn_id),
            .text = std::move(text),
        });
        return;
    }

    if (**kind == "agent_thought_chunk") {
        auto content = json::findJsonMember(update_json, "content");
        if (!content || !*content) return;
        std::string text = extractContentBlockText(**content);
        if (text.empty()) return;

        std::string turn_id;
        {
            const std::lock_guard lock(active_turn_mutex_);
            if (active_turn_) turn_id = active_turn_->turn_id;
        }
        emitEvent({
            .type = GravityEventType::ThoughtDelta,
            .turn_id = std::move(turn_id),
            .text = std::move(text),
        });
        return;
    }

    if (**kind == "tool_call" || **kind == "tool_call_update") {
        handleToolUpdate(update_json, **kind == "tool_call");
        return;
    }

    if (**kind == "config_option_update") {
        auto options = json::findJsonMember(update_json, "configOptions");
        if (options && *options && **options != "null") {
            parseConfigOptionsArray(**options);
        }
        return;
    }

    if (**kind == "current_mode_update") {
        auto mode_id = json::nullableJsonStringMember(update_json, "currentModeId");
        if (mode_id && *mode_id) {
            const std::lock_guard lock(state_mutex_);
            active_mode_ = std::move(**mode_id);
        }
        return;
    }

    if (**kind == "usage_update") {
        auto used = json::jsonUnsignedMember(update_json, "used");
        auto size = json::jsonUnsignedMember(update_json, "size");
        const std::lock_guard lock(state_mutex_);
        if (used && *used) context_tokens_ = **used;
        if (size && *size && **size > 0) context_limit_tokens_ = **size;
        return;
    }
}

void GravityApi::handleToolUpdate(const std::string_view update_json, const bool initial) {
    auto call_id = json::nullableJsonStringMember(update_json, "toolCallId");
    if (!call_id || !*call_id || (*call_id)->empty()) return;

    auto title = json::nullableJsonStringMember(update_json, "title");
    auto kind = json::nullableJsonStringMember(update_json, "kind");
    auto status = json::nullableJsonStringMember(update_json, "status");
    auto raw_input = json::findJsonMember(update_json, "rawInput");
    auto raw_output = json::findJsonMember(update_json, "rawOutput");
    auto content = json::findJsonMember(update_json, "content");

    std::optional<GravityEvent> start_event;
    std::optional<GravityEvent> finish_event;

    {
        const std::lock_guard lock(active_turn_mutex_);
        if (!active_turn_) return;

        TrackedTool& tool = active_turn_->tools[**call_id];
        if (tool.call_id.empty()) tool.call_id = **call_id;
        if (kind && *kind && !(*kind)->empty()) tool.kind = **kind;
        if (title && *title && !(*title)->empty()) tool.name = **title;

        const std::string_view input_view = (raw_input && *raw_input && **raw_input != "null") ? **raw_input : "";
        const std::string_view output_view = (raw_output && *raw_output && **raw_output != "null") ? **raw_output : "";
        if (isCodeModeToolCall(tool.name, input_view)) {
            tool.name = "execute";
            if (std::string summary = summarizeCodeModeInput(input_view); !summary.empty()) {
                tool.args = std::move(summary);
            } else if (!input_view.empty() && tool.args.empty()) {
                tool.args = boundText(input_view, maximum_tool_output_bytes);
            }
        } else if (const std::string command = extractToolCommand(input_view, output_view); !command.empty()) {
            tool.command = command;
            tool.name = "bash";
            tool.args = makeCommandJson(command);
        } else if (!input_view.empty() && tool.args.empty()) {
            tool.args = boundText(input_view, maximum_tool_output_bytes);
        }

        if (tool.name.empty()) {
            tool.name = !tool.kind.empty() ? tool.kind : std::string("tool");
        }

        if (content && *content && **content != "null") {
            ExtractedToolContent extracted = extractToolContent(**content);
            if (!extracted.text.empty()) tool.output = std::move(extracted.text);
            if (extracted.edit) tool.edit = std::move(extracted.edit);
        }
        if (!output_view.empty() && tool.output.empty()) {
            tool.output = extractRawOutputText(output_view);
        }

        std::string status_str;
        if (status && *status) {
            status_str = **status;
        } else if (initial) {
            status_str = "pending";
        }

        if (!tool.started) {
            tool.started = true;
            const ToolCallRecord record{
                .call_id = tool.call_id,
                .name = tool.name,
                .arguments = tool.args,
            };
            active_turn_->tool_calls.push_back(record);
            active_turn_->saved_items.push_back(toolCallItem(record));
            start_event = GravityEvent{
                .type = GravityEventType::ToolStarted,
                .turn_id = active_turn_->turn_id,
                .call_id = tool.call_id,
                .tool_name = tool.name,
                .text = tool.args,
            };
        }

        if (!tool.finished && (status_str == "completed" || status_str == "failed")) {
            tool.finished = true;
            tool.succeeded = (status_str == "completed");
            std::string saved_out = tool.output;
            if (!tool.succeeded && !saved_out.starts_with("Error:")) {
                saved_out = saved_out.empty() ? "Error: tool failed" : "Error: " + saved_out;
            }
            active_turn_->saved_items.push_back(toolOutputItem({
                .call_id = tool.call_id,
                .output = saved_out,
            }));
            finish_event = GravityEvent{
                .type = GravityEventType::ToolFinished,
                .turn_id = active_turn_->turn_id,
                .call_id = tool.call_id,
                .tool_name = tool.name,
                .text = tool.output,
                .edit = tool.edit,
                .succeeded = tool.succeeded,
            };
        }
    }

    if (start_event) emitEvent(*start_event);
    if (finish_event) emitEvent(*finish_event);
}

std::expected<std::string, AcpRpcError> GravityApi::handleIncomingRequest(const AcpIncomingRequest& request,
                                                                          std::stop_token stop_token) {
    if (request.method == "session/request_permission") {
        return handlePermissionRequest(request.raw_id, request.params, std::move(stop_token));
    }
    return std::unexpected(AcpRpcError{
        .code = method_not_found_code,
        .message = "Method not supported by MicroGravity: " + request.method,
    });
}

std::expected<std::string, AcpRpcError> GravityApi::handlePermissionRequest(const std::string_view raw_id,
                                                                            const std::string_view params_json,
                                                                            std::stop_token stop_token) {
    PermissionRequest req;
    if (auto decoded_id = json::string(raw_id)) {
        req.request_id = std::move(*decoded_id);
    } else {
        req.request_id = std::string(raw_id);
    }

    if (auto tc = json::findJsonMember(params_json, "toolCall"); tc && *tc && **tc != "null") {
        if (auto id = json::nullableJsonStringMember(**tc, "toolCallId"); id && *id) req.tool_call_id = std::move(**id);
        if (auto title = json::nullableJsonStringMember(**tc, "title"); title && *title) req.title = std::move(**title);
        if (auto kind = json::nullableJsonStringMember(**tc, "kind"); kind && *kind) req.kind = std::move(**kind);
        if (auto raw_input = json::findJsonMember(**tc, "rawInput"); raw_input && *raw_input && **raw_input != "null") {
            if (isCodeModeToolCall(req.title, **raw_input)) {
                const std::string summary = summarizeCodeModeInput(**raw_input);
                req.detail = !summary.empty() ? summary : boundText(**raw_input, 512);
            } else {
                const std::string command = extractToolCommand(**raw_input, {});
                req.detail = !command.empty() ? command : boundText(**raw_input, 512);
            }
        }
    }
    req.is_question = req.tool_call_id.starts_with("interaction_");
    if (req.title.empty()) {
        req.title = req.is_question ? "Antigravity asks" : "Permission required";
    }

    if (auto opts = json::findJsonMember(params_json, "options"); opts && *opts && **opts != "null") {
        if (auto elements = json::jsonArrayElements(**opts)) {
            for (const std::string_view entry : *elements) {
                auto option_id = json::nullableJsonStringMember(entry, "optionId");
                if (!option_id || !*option_id || (*option_id)->empty()) continue;
                auto name = json::nullableJsonStringMember(entry, "name");
                auto kind = json::nullableJsonStringMember(entry, "kind");
                req.options.push_back({
                    .option_id = std::move(**option_id),
                    .name = (name && *name && !(*name)->empty()) ? std::move(**name) : std::string(),
                    .kind = (kind && *kind) ? std::move(**kind) : std::string(),
                    .warning = extractSecurityWarning(entry),
                });
                if (req.options.back().name.empty()) {
                    req.options.back().name = req.options.back().option_id;
                }
            }
        }
    }

    if (config_.auto_approve_permissions && !req.is_question) {
        for (const std::string_view preferred : {"allow_once", "allow_always"}) {
            for (const PermissionOption& option : req.options) {
                if (option.kind == preferred) {
                    return permissionOutcomeSelected(option.option_id);
                }
            }
        }
        if (!req.options.empty()) {
            return permissionOutcomeSelected(req.options.front().option_id);
        }
    }

    if (!config_.permission_handler) {
        for (const PermissionOption& option : req.options) {
            if (option.kind == "reject_once" || option.kind == "reject_always") {
                return permissionOutcomeSelected(option.option_id);
            }
        }
        return std::string(permissionOutcomeCancelled());
    }

    // Also observe the active turn's stop token so Ctrl-C / Esc cancels prompts.
    std::stop_source combined_stop;
    const std::stop_callback client_cb(stop_token, [&combined_stop] { combined_stop.request_stop(); });
    std::stop_token turn_token;
    {
        const std::lock_guard lock(turn_mutex_);
        if (active_turn_stop_) turn_token = active_turn_stop_->get_token();
    }
    const std::stop_callback turn_cb(turn_token, [&combined_stop] { combined_stop.request_stop(); });

    const PermissionDecision decision = config_.permission_handler(req, combined_stop.get_token());
    if (decision.cancelled || decision.option_id.empty()) {
        return std::string(permissionOutcomeCancelled());
    }
    return permissionOutcomeSelected(decision.option_id);
}

std::expected<GravityApiResponse, std::string> GravityApi::sendUserMessage(const std::string_view message) {
    if (message.empty()) {
        return std::unexpected("Message cannot be empty");
    }

    if (auto initialized = initializeConversation(); !initialized) {
        emitEvent({.type = GravityEventType::Error, .text = initialized.error()});
        return std::unexpected(initialized.error());
    }

    std::stop_token stop_token;
    {
        const std::lock_guard lock(turn_mutex_);
        if (shutdown_requested_) return std::unexpected("Antigravity session is shutting down");
        if (turn_running_) return std::unexpected("A turn is already in progress");
        turn_running_ = true;
        turn_interrupted_ = false;
        active_turn_stop_.emplace();
        stop_token = active_turn_stop_->get_token();
    }

    struct TurnGuard {
        GravityApi& api;
        explicit TurnGuard(GravityApi& target) : api(target) {}
        TurnGuard(const TurnGuard&) = delete;
        TurnGuard& operator=(const TurnGuard&) = delete;
        TurnGuard(TurnGuard&&) = delete;
        TurnGuard& operator=(TurnGuard&&) = delete;
        ~TurnGuard() {
            {
                const std::lock_guard lock(api.active_turn_mutex_);
                api.active_turn_.reset();
            }
            const std::lock_guard lock(api.turn_mutex_);
            api.turn_running_ = false;
            api.active_turn_stop_.reset();
        }
    };
    const TurnGuard guard{*this};

    const std::string turn_id = makeUuid();
    {
        const std::lock_guard lock(active_turn_mutex_);
        active_turn_.emplace(ActiveTurnState{
            .turn_id = turn_id,
            .assistant_text = {},
            .tool_calls = {},
            .saved_items = {userMessageItem(message)},
            .tools = {},
        });
    }

    emitEvent({.type = GravityEventType::TurnStarted, .turn_id = turn_id});

    std::shared_ptr<AcpClient> client;
    std::string session_id;
    {
        const std::lock_guard lock(state_mutex_);
        client = client_;
        session_id = session_id_;
    }
    if (!client || session_id.empty()) {
        const std::string err = "ACP session is not connected";
        emitEvent({.type = GravityEventType::Error, .turn_id = turn_id, .text = err});
        return std::unexpected(err);
    }

    std::string params = R"({"sessionId":)";
    json::appendJsonString(params, session_id);
    params += R"(,"prompt":[{"type":"text","text":)";
    json::appendJsonString(params, message);
    params += "}]}";

    // Wait indefinitely for the prompt turn; interrupt() sends session/cancel
    // and awaits the agent's cancelled stopReason cleanly.
    auto rpc = client->request("session/prompt", params, std::chrono::milliseconds(0), stop_token, false);

    bool interrupted = false;
    {
        const std::lock_guard lock(turn_mutex_);
        interrupted = turn_interrupted_ || stop_token.stop_requested();
    }

    ActiveTurnState completed_turn;
    {
        const std::lock_guard lock(active_turn_mutex_);
        if (active_turn_) completed_turn = std::move(*active_turn_);
    }

    if (!rpc) {
        if (interrupted) {
            if (!completed_turn.assistant_text.empty()) {
                completed_turn.saved_items.push_back(assistantMessageItem(completed_turn.assistant_text));
            }
            if (conversation_file_) {
                const auto saved =
                    conversation_file_->appendTurn(next_turn_number_++, turn_id, completed_turn.saved_items);
                (void)saved;
            }
            emitEvent({.type = GravityEventType::TurnInterrupted,
                       .turn_id = turn_id,
                       .text = std::string(interrupted_message)});
            return std::unexpected(std::string(interrupted_message));
        }
        const std::string err = formatRpcError("ACP prompt failed", rpc.error());
        emitEvent({.type = GravityEventType::Error, .turn_id = turn_id, .text = err});
        return std::unexpected(err);
    }

    auto stop_reason_member = json::nullableJsonStringMember(*rpc, "stopReason");
    const std::string stop_reason = (stop_reason_member && *stop_reason_member) ? **stop_reason_member : "end_turn";

    if (auto usage = json::findJsonMember(*rpc, "usage"); usage && *usage && **usage != "null") {
        auto input = json::jsonUnsignedMember(**usage, "inputTokens");
        if (!input || !*input) input = json::jsonUnsignedMember(**usage, "totalTokens");
        if (input && *input) {
            const std::lock_guard lock(state_mutex_);
            context_tokens_ = **input;
        }
    }

    if (!completed_turn.assistant_text.empty()) {
        completed_turn.saved_items.push_back(assistantMessageItem(completed_turn.assistant_text));
    }

    if (stop_reason == "cancelled" || interrupted) {
        if (conversation_file_) {
            const auto saved = conversation_file_->appendTurn(next_turn_number_++, turn_id, completed_turn.saved_items);
            (void)saved;
        }
        emitEvent(
            {.type = GravityEventType::TurnInterrupted, .turn_id = turn_id, .text = std::string(interrupted_message)});
        return std::unexpected(std::string(interrupted_message));
    }

    if (conversation_file_) {
        if (auto saved = conversation_file_->appendTurn(next_turn_number_++, turn_id, completed_turn.saved_items);
            !saved) {
            emitEvent({.type = GravityEventType::Error, .turn_id = turn_id, .text = saved.error()});
            return std::unexpected(saved.error());
        }
    }

    emitEvent({
        .type = GravityEventType::TurnCompleted,
        .turn_id = turn_id,
        .text = completed_turn.assistant_text,
    });

    std::size_t tokens = 0;
    {
        const std::lock_guard lock(state_mutex_);
        tokens = context_tokens_;
    }

    return GravityApiResponse{
        .text = std::move(completed_turn.assistant_text),
        .stop_reason = stop_reason,
        .tool_calls = std::move(completed_turn.tool_calls),
        .context_tokens = tokens,
    };
}

void GravityApi::interrupt() noexcept {
    bool already_interrupted = false;
    {
        const std::lock_guard lock(turn_mutex_);
        if (!turn_running_) return;
        already_interrupted = turn_interrupted_;
        turn_interrupted_ = true;
        if (active_turn_stop_) {
            active_turn_stop_->request_stop();
        }
    }

    std::shared_ptr<AcpClient> client;
    std::string session_id;
    {
        const std::lock_guard lock(state_mutex_);
        client = client_;
        session_id = session_id_;
    }
    if (!client) return;

    if (already_interrupted) {
        // A second interrupt force-closes a wedged ACP process.
        client->close();
        return;
    }
    if (!session_id.empty()) {
        std::string params = R"({"sessionId":)";
        json::appendJsonString(params, session_id);
        params += '}';
        const auto sent = client->notify("session/cancel", params);
        (void)sent;
    }
}

void GravityApi::shutdown() noexcept {
    {
        const std::lock_guard lock(turn_mutex_);
        shutdown_requested_ = true;
        if (turn_running_) {
            turn_interrupted_ = true;
            if (active_turn_stop_) {
                active_turn_stop_->request_stop();
            }
        }
    }

    std::shared_ptr<AcpClient> client;
    std::string session_id;
    bool supports_close = false;
    {
        const std::lock_guard lock(state_mutex_);
        client = std::move(client_);
        session_id = session_id_;
        supports_close = capabilities_.close_session;
    }

    if (client) {
        if (!session_id.empty() && !turnInProgress() && supports_close) {
            std::string params = R"({"sessionId":)";
            json::appendJsonString(params, session_id);
            params += '}';
            const auto closed = client->request("session/close", params, std::chrono::seconds(2));
            (void)closed;
        }
        client->close();
    }
}

std::expected<void, std::string> GravityApi::resetConversation() {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot reset conversation while a turn is running");
        if (shutdown_requested_) return std::unexpected("Antigravity session is shutting down");
    }

    std::shared_ptr<AcpClient> client;
    std::string old_session;
    bool supports_close = false;
    std::string keep_model;
    std::string keep_effort;
    std::string keep_mode;
    {
        const std::lock_guard lock(state_mutex_);
        client = client_;
        old_session = session_id_;
        supports_close = capabilities_.close_session;
        keep_model = active_model_;
        keep_effort = active_effort_;
        keep_mode = active_mode_;
    }

    if (client && !old_session.empty() && supports_close) {
        std::string close_params = R"({"sessionId":)";
        json::appendJsonString(close_params, old_session);
        close_params += '}';
        const auto closed = client->request("session/close", close_params, std::chrono::seconds(5));
        (void)closed;
    }

    config_.resume_session_id.reset();
    config_.resume_conversation.reset();
    config_.model = keep_model;
    config_.reasoning_effort = keep_effort;
    config_.mode = keep_mode;
    conversation_file_.reset();
    conversation_initialized_ = false;
    next_turn_number_ = 1;
    {
        const std::lock_guard lock(state_mutex_);
        session_id_.clear();
        context_tokens_ = 0;
    }

    return initializeConversation();
}

std::expected<void, std::string> GravityApi::setExtraMcpServers(std::vector<McpStdioServerConfig> servers,
                                                                std::string extra_system_prompt) {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot reconfigure MCP servers while a turn is running");
        if (shutdown_requested_) return std::unexpected("Antigravity session is shutting down");
    }
    config_.extra_mcp_servers = std::move(servers);
    config_.extra_system_prompt = std::move(extra_system_prompt);
    if (!conversation_initialized_) {
        return {};
    }
    return resetConversation();
}

std::expected<GravityApiStatus, std::string> GravityApi::status() const {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Status is not available while a turn is running");
    }
    const std::lock_guard lock(state_mutex_);
    return GravityApiStatus{
        .session_id = session_id_,
        .agent_name = agent_name_,
        .agent_version = agent_version_,
        .model = active_model_,
        .model_label = active_model_label_.empty() ? active_model_ : active_model_label_,
        .reasoning_effort = active_effort_,
        .mode = active_mode_,
        .code_mode = config_.code_mode,
        .saved_turns = conversation_file_ ? conversation_file_->turnCount() : 0,
        .context_tokens = context_tokens_,
        .context_limit_tokens = context_limit_tokens_,
        .models = models_,
        .efforts = efforts_,
        .modes = modes_,
    };
}

std::expected<void, std::string> GravityApi::setModel(const std::string_view model) {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot change model while a turn is running");
    }
    if (model.empty()) return std::unexpected("Model name cannot be empty");

    std::string config_id;
    bool use_config_option = false;
    std::string resolved(model);
    std::vector<ConfigChoice> available;
    {
        const std::lock_guard lock(state_mutex_);
        config_id = model_config_id_;
        use_config_option = has_model_config_option_;
        available = models_;
    }

    if (!available.empty()) {
        auto matched = matchChoiceValue(available, model);
        if (!matched) {
            return std::unexpected("Unsupported model '" + std::string(model) +
                                   "' (expected one of: " + formatChoiceList(available) + ")");
        }
        resolved = std::move(*matched);
    }

    if (use_config_option) {
        if (auto changed = setConfigOptionInternal(config_id, resolved); !changed) {
            return changed;
        }
    } else {
        std::shared_ptr<AcpClient> client;
        std::string sid;
        {
            const std::lock_guard lock(state_mutex_);
            client = client_;
            sid = session_id_;
        }
        if (!client || sid.empty()) return std::unexpected("Antigravity session is not initialized");
        std::string params = R"({"sessionId":)";
        json::appendJsonString(params, sid);
        params += R"(,"modelId":)";
        json::appendJsonString(params, resolved);
        params += '}';
        const auto timeout = std::chrono::seconds(std::max<long>(5, config_.request_timeout_seconds));
        auto changed = client->request("session/set_model", params, timeout);
        if (!changed) return std::unexpected(formatRpcError("session/set_model failed", changed.error()));
    }

    {
        const std::lock_guard lock(state_mutex_);
        active_model_ = resolved;
        active_model_label_ = labelForChoice(models_, resolved);
    }
    if (conversation_file_) {
        auto recorded = conversation_file_->appendModel(resolved);
        if (!recorded) return recorded;
    }
    return {};
}

std::expected<void, std::string> GravityApi::setReasoningEffort(const std::string_view effort) {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot change reasoning effort while a turn is running");
    }
    if (effort.empty()) return std::unexpected("Reasoning effort cannot be empty");

    std::string config_id;
    std::vector<ConfigChoice> available;
    {
        const std::lock_guard lock(state_mutex_);
        config_id = effort_config_id_;
        available = efforts_;
    }

    if (config_id.empty()) {
        return std::unexpected("The current model does not expose a configurable thinking effort");
    }

    std::string resolved(effort);
    if (!available.empty()) {
        auto matched = matchChoiceValue(available, effort);
        if (!matched) {
            return std::unexpected("Unsupported reasoning effort '" + std::string(effort) +
                                   "' (expected one of: " + formatChoiceList(available) + ")");
        }
        resolved = std::move(*matched);
    }

    if (auto changed = setConfigOptionInternal(config_id, resolved); !changed) {
        return changed;
    }
    {
        const std::lock_guard lock(state_mutex_);
        active_effort_ = resolved;
    }
    return {};
}

std::expected<void, std::string> GravityApi::setMode(const std::string_view mode) {
    {
        const std::lock_guard lock(turn_mutex_);
        if (turn_running_) return std::unexpected("Cannot change mode while a turn is running");
    }
    if (mode.empty()) return std::unexpected("Mode cannot be empty");

    std::string config_id;
    bool use_config_option = false;
    std::vector<ConfigChoice> available;
    {
        const std::lock_guard lock(state_mutex_);
        config_id = mode_config_id_;
        use_config_option = has_mode_config_option_;
        available = modes_;
    }

    std::string resolved(mode);
    if (!available.empty()) {
        auto matched = matchChoiceValue(available, mode);
        if (!matched) {
            return std::unexpected("Unsupported mode '" + std::string(mode) +
                                   "' (expected one of: " + formatChoiceList(available) + ")");
        }
        resolved = std::move(*matched);
    }

    if (use_config_option) {
        if (auto changed = setConfigOptionInternal(config_id, resolved); !changed) {
            return changed;
        }
    } else {
        std::shared_ptr<AcpClient> client;
        std::string sid;
        {
            const std::lock_guard lock(state_mutex_);
            client = client_;
            sid = session_id_;
        }
        if (!client || sid.empty()) return std::unexpected("Antigravity session is not initialized");
        std::string params = R"({"sessionId":)";
        json::appendJsonString(params, sid);
        params += R"(,"modeId":)";
        json::appendJsonString(params, resolved);
        params += '}';
        const auto timeout = std::chrono::seconds(std::max<long>(5, config_.request_timeout_seconds));
        auto changed = client->request("session/set_mode", params, timeout);
        if (!changed) return std::unexpected(formatRpcError("session/set_mode failed", changed.error()));
    }

    {
        const std::lock_guard lock(state_mutex_);
        active_mode_ = resolved;
    }
    return {};
}

std::expected<std::vector<SavedTurn>, std::string> GravityApi::readHistoryBefore(
    const std::size_t cursor, const std::size_t maximum_bytes) const {
    if (!conversation_file_) {
        return std::vector<SavedTurn>{};
    }
    return conversation_file_->readTurnsBefore(cursor, maximum_bytes);
}

std::size_t GravityApi::savedTurnCount() const { return conversation_file_ ? conversation_file_->turnCount() : 0; }

bool GravityApi::turnInProgress() const noexcept {
    const std::lock_guard lock(turn_mutex_);
    return turn_running_;
}

std::optional<std::string> GravityApi::conversationId() const {
    const std::lock_guard lock(state_mutex_);
    if (session_id_.empty()) return std::nullopt;
    return session_id_;
}

std::string GravityApi::model() const {
    const std::lock_guard lock(state_mutex_);
    return active_model_;
}

std::string GravityApi::reasoningEffort() const {
    const std::lock_guard lock(state_mutex_);
    return active_effort_;
}

std::string GravityApi::mode() const {
    const std::lock_guard lock(state_mutex_);
    return active_mode_;
}

}  // namespace microgravity
