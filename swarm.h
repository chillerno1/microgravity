// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <istream>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "api.h"
#include "event-emitter.h"

namespace microgravity {

enum class SwarmWorkerState : std::uint8_t {
    Working,
    Waiting,
    Failed,
    Killed,
};

std::string_view swarmWorkerStateName(SwarmWorkerState state) noexcept;

struct SwarmBoardMessage {
    std::uint64_t seq = 0;
    std::string timestamp;
    std::string from;
    std::string to;
    std::string text;
};

struct SwarmWorkerSnapshot {
    std::string name;
    std::string model;
    std::string effort;
    std::string workspace;
    std::string working_directory;
    std::string branch;
    std::string current_tool;
    std::string last_summary;
    SwarmWorkerState state = SwarmWorkerState::Waiting;
    bool merged = false;
};

struct SwarmSnapshot {
    std::string id;
    std::string board_path;
    std::vector<SwarmWorkerSnapshot> workers;
    std::vector<SwarmBoardMessage> board;
};

struct SwarmOptions {
    GravityApiConfig base_config;
    std::size_t max_workers = 4;
    // Invoked on worker threads when a worker emits a streaming GravityEvent.
    std::function<void(const std::string& worker_name, const GravityEvent& event)> on_worker_event;
    // Invoked whenever roster state or the shared board changes.
    std::function<void()> on_state_change;
};

// In-process coordinator for a minimalist MicroGravity swarm: owns live worker
// GravityApi sessions, temporary git worktrees, the append-only JSONL board,
// and a private AF_UNIX socket bridged by `microgravity mcp-swarm`.
class SwarmManager {
public:
    static std::expected<std::unique_ptr<SwarmManager>, std::string> start(SwarmOptions options);

    ~SwarmManager();
    SwarmManager(const SwarmManager&) = delete;
    SwarmManager& operator=(const SwarmManager&) = delete;
    SwarmManager(SwarmManager&&) = delete;
    SwarmManager& operator=(SwarmManager&&) = delete;

    [[nodiscard]] McpStdioServerConfig mcpServerConfigFor(std::string_view member) const;
    [[nodiscard]] std::string coordinatorInstructions() const;
    [[nodiscard]] std::string id() const;
    [[nodiscard]] std::string socketPath() const;
    [[nodiscard]] SwarmSnapshot snapshot() const;

    // Direct helpers for TUI/slash commands (identical to MCP board/kill ops).
    std::expected<std::string, std::string> postMessage(std::string_view from, std::string_view to,
                                                        std::string_view text);
    std::expected<std::string, std::string> killWorker(std::string_view name, bool delete_branch = false);
    void shutdown();

private:
    struct Impl;
    explicit SwarmManager(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Runs the stdio JSON-RPC 2.0 MCP bridge (`microgravity mcp-swarm`) that
// forwards swarm tool calls to the active SwarmManager's AF_UNIX socket.
int runSwarmMcpBridge(std::string_view socket_path, std::string_view member, std::istream& input, std::ostream& output);

}  // namespace microgravity
