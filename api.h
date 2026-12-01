// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "acp-client.h"
#include "codemode.h"
#include "conversation.h"
#include "edit.h"
#include "event-emitter.h"
#include "response-item.h"

namespace microgravity {

// Accepted CLI/environment effort values before connecting to the agent.
std::span<const std::string_view> knownEffortValues() noexcept;

// Checks a user-facing effort value. `source` names where the value came from
// ("--effort", "MICROGRAVITY_EFFORT", or "/effort") in the error message.
std::expected<void, std::string> validateEffortValue(std::string_view effort, std::string_view source);

// Loads optional global instructions from $MICROGRAVITY_HOME/AGENTS.override.md
// or AGENTS.md (at most 32 KiB). Returns empty string when neither exists.
std::expected<std::string, std::string> loadGlobalInstructions();

struct ConfigChoice {
    std::string value;
    std::string label;
    std::string description;
};

struct PermissionOption {
    std::string option_id;
    std::string name;
    std::string kind;
    std::string warning;
};

struct PermissionRequest {
    std::string request_id;
    std::string tool_call_id;
    std::string title;
    std::string kind;
    std::string detail;
    bool is_question = false;
    std::vector<PermissionOption> options;
};

struct PermissionDecision {
    bool cancelled = false;
    std::string option_id;
};

using PermissionHandler = std::function<PermissionDecision(const PermissionRequest&, std::stop_token)>;

struct RemoteSessionSummary {
    std::string session_id;
    std::string cwd;
    std::string title;
    std::string updated_at;
};

struct McpStdioServerConfig {
    std::string name;
    std::string command;
    std::vector<std::string> args;
};

struct GravityApiConfig {
    std::string acp_command = "agy";
    std::vector<std::string> acp_args = {"acp"};
    std::string working_directory;
    std::vector<std::string> additional_directories;
    // Empty leaves the Antigravity account's default selection in place.
    std::string model;
    std::string reasoning_effort;
    std::string mode;
    std::string auth_method;
    // Optional AGENTS.md text sent via _meta.antigravity.systemPrompt.append.
    std::string system_prompt_append;
    // Extra harness-supplied instructions (e.g. swarm coordinator guidance).
    std::string extra_system_prompt;
    // Built-in Code Mode MCP batch executor policy (soft, strict, or off).
    CodeMode code_mode = CodeMode::Soft;
    // Absolute path to the microgravity binary used to launch `mcp-codemode`.
    // Empty resolves the running executable automatically.
    std::string code_mode_command;
    // Additional stdio MCP servers attached to ACP session setup (e.g. swarm).
    std::vector<McpStdioServerConfig> extra_mcp_servers;
    std::optional<std::string> resume_session_id;
    std::optional<std::filesystem::path> resume_conversation;
    bool auto_approve_permissions = false;
    bool persist_conversation = true;
    long request_timeout_seconds = 60;
    PermissionHandler permission_handler;
};

struct GravityApiStatus {
    std::string session_id;
    std::string agent_name;
    std::string agent_version;
    std::string model;
    std::string model_label;
    std::string reasoning_effort;
    std::string mode;
    CodeMode code_mode = CodeMode::Soft;
    std::size_t saved_turns = 0;
    std::size_t context_tokens = 0;
    std::size_t context_limit_tokens = 0;
    std::vector<ConfigChoice> models;
    std::vector<ConfigChoice> efforts;
    std::vector<ConfigChoice> modes;
};

struct GravityApiResponse {
    std::string text;
    std::string stop_reason;
    std::vector<ToolCallRecord> tool_calls;
    std::size_t context_tokens = 0;
};

// Queries the Antigravity ACP server's saved session list (`session/list`).
std::expected<std::vector<RemoteSessionSummary>, std::string> listRemoteSessions(const GravityApiConfig& config);

// Calls ACP `logout` (or `auth/logout`) on the Antigravity ACP server.
std::expected<void, std::string> logoutAntigravity(const GravityApiConfig& config);

// A synchronous, stateful Antigravity ACP conversation. sendUserMessage() runs
// one complete agent turn and returns when the turn completes, fails, or is
// interrupted. Interactive front ends call it on one worker thread.
class GravityApi {
public:
    explicit GravityApi(GravityApiConfig config);

    // The emitter must outlive this GravityApi.
    GravityApi(GravityApiConfig config, GravityEventEmitter& events);

    ~GravityApi();
    GravityApi(const GravityApi&) = delete;
    GravityApi& operator=(const GravityApi&) = delete;
    GravityApi(GravityApi&&) = delete;
    GravityApi& operator=(GravityApi&&) = delete;

    std::expected<GravityApiResponse, std::string> sendUserMessage(std::string_view message);

    // Spawns `agy acp`, initializes ACP, creates or resumes the session,
    // applies startup model/effort/mode overrides, and opens local history.
    std::expected<void, std::string> initializeConversation();

    std::expected<std::vector<SavedTurn>, std::string> readHistoryBefore(std::size_t cursor,
                                                                         std::size_t maximum_bytes) const;
    [[nodiscard]] std::size_t savedTurnCount() const;

    // Safe to call from another thread while sendUserMessage() is running.
    void interrupt() noexcept;

    // Rejected while a turn is active so session state has a single owner.
    std::expected<void, std::string> resetConversation();

    // Attaches or clears extra stdio MCP servers (such as swarm) and extra
    // prompt guidance, restarting the ACP session so the agent loads them.
    std::expected<void, std::string> setExtraMcpServers(std::vector<McpStdioServerConfig> servers,
                                                        std::string extra_system_prompt);

    [[nodiscard]] const GravityApiConfig& config() const noexcept { return config_; }

    std::expected<GravityApiStatus, std::string> status() const;
    std::expected<void, std::string> setModel(std::string_view model);
    std::expected<void, std::string> setReasoningEffort(std::string_view effort);
    std::expected<void, std::string> setMode(std::string_view mode);

    void shutdown() noexcept;

    [[nodiscard]] bool turnInProgress() const noexcept;
    [[nodiscard]] std::optional<std::string> conversationId() const;
    [[nodiscard]] std::string model() const;
    [[nodiscard]] std::string reasoningEffort() const;
    [[nodiscard]] std::string mode() const;

private:
    struct AgentCapabilities {
        bool load_session = false;
        bool resume_session = false;
        bool close_session = false;
        bool list_sessions = false;
        bool logout = false;
        bool additional_directories = false;
        bool system_prompt_append = false;
    };

    struct TrackedTool {
        std::string call_id;
        std::string name;
        std::string kind;
        std::string command;
        std::string args;
        std::string output;
        std::shared_ptr<const EditResult> edit;
        bool started = false;
        bool finished = false;
        bool succeeded = true;
    };

    struct ActiveTurnState {
        std::string turn_id;
        std::string assistant_text;
        std::vector<ToolCallRecord> tool_calls;
        std::vector<std::string> saved_items;
        std::unordered_map<std::string, TrackedTool> tools;
    };

    std::expected<void, std::string> ensureConnected();
    std::expected<void, std::string> openOrResumeSession(bool allow_auth_retry);
    std::expected<void, std::string> applyStartupOptions();
    std::expected<void, std::string> openLocalConversation(bool resumed_existing);
    std::expected<void, std::string> setConfigOptionInternal(std::string_view config_id, std::string_view value);

    void parseSessionSetupResponse(std::string_view response_json);
    void parseConfigOptionsArray(std::string_view array_json);
    void handleNotification(std::string_view method, std::string_view params_json);
    void handleSessionUpdate(std::string_view update_json);
    void handleToolUpdate(std::string_view update_json, bool initial);
    std::expected<std::string, AcpRpcError> handleIncomingRequest(const AcpIncomingRequest& request,
                                                                  std::stop_token stop_token);
    std::expected<std::string, AcpRpcError> handlePermissionRequest(std::string_view raw_id,
                                                                    std::string_view params_json,
                                                                    std::stop_token stop_token);

    [[nodiscard]] std::string buildSessionSetupParams(std::optional<std::string_view> resume_id) const;
    void emitEvent(const GravityEvent& event) const noexcept;

    GravityApiConfig config_;
    GravityEventEmitter* events_ = nullptr;

    mutable std::mutex state_mutex_;
    std::shared_ptr<AcpClient> client_;
    AgentCapabilities capabilities_;
    std::string agent_name_;
    std::string agent_version_;
    std::string session_id_;
    std::string model_config_id_ = "model";
    std::string effort_config_id_;
    std::string mode_config_id_;
    bool has_model_config_option_ = false;
    bool has_mode_config_option_ = false;
    std::string active_model_;
    std::string active_model_label_;
    std::string active_effort_;
    std::string active_mode_;
    std::vector<ConfigChoice> models_;
    std::vector<ConfigChoice> efforts_;
    std::vector<ConfigChoice> modes_;
    std::size_t context_tokens_ = 0;
    std::size_t context_limit_tokens_ = 0;

    std::optional<ConversationFile> conversation_file_;
    bool conversation_initialized_ = false;
    std::uint64_t next_turn_number_ = 1;

    std::mutex active_turn_mutex_;
    std::optional<ActiveTurnState> active_turn_;

    mutable std::mutex turn_mutex_;
    bool turn_running_ = false;
    bool turn_interrupted_ = false;
    bool shutdown_requested_ = false;
    std::optional<std::stop_source> active_turn_stop_;
};

}  // namespace microgravity
