// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace microgravity {

struct AcpProcessConfig {
    std::string command = "agy";
    std::vector<std::string> args = {"acp"};
    std::string working_directory;
};

struct AcpRpcError {
    int code = 0;
    std::string message;
    std::string data;
    bool transport_error = false;
};

struct AcpIncomingRequest {
    std::string raw_id;
    std::string method;
    std::string params;
};

struct AcpCallbacks {
    std::function<void(std::string_view method, std::string_view params)> on_notification;
    // Returns the JSON text of the JSON-RPC `result` object, or an AcpRpcError
    // to send back as a JSON-RPC `error` object. Runs on a dedicated incoming
    // request thread so it never stalls the stdout reader.
    std::function<std::expected<std::string, AcpRpcError>(const AcpIncomingRequest&, std::stop_token)> on_request;
    std::function<void(std::string_view chunk)> on_stderr;
};

// Bidirectional JSON-RPC 2.0 client over newline-delimited stdio to an ACP
// subprocess (such as `agy acp`). Owns the child process group and tears it
// down cleanly on close() or destruction.
class AcpClient {
public:
    static std::expected<std::unique_ptr<AcpClient>, std::string> start(const AcpProcessConfig& config,
                                                                        AcpCallbacks callbacks);

    ~AcpClient();
    AcpClient(const AcpClient&) = delete;
    AcpClient& operator=(const AcpClient&) = delete;
    AcpClient(AcpClient&&) = delete;
    AcpClient& operator=(AcpClient&&) = delete;

    // Sends a JSON-RPC request and waits for the matching response.
    // `timeout` of 0 waits indefinitely until a reply arrives, stop_token is
    // requested (only when `abort_on_stop` is true), or the process exits.
    std::expected<std::string, AcpRpcError> request(std::string_view method, std::string_view params_json,
                                                    std::chrono::milliseconds timeout = std::chrono::seconds(60),
                                                    std::stop_token stop_token = {}, bool abort_on_stop = false);

    std::expected<void, std::string> notify(std::string_view method, std::string_view params_json);

    void close() noexcept;

    [[nodiscard]] bool isClosed() const noexcept;
    [[nodiscard]] std::string stderrTail() const;

private:
    struct PendingRequest {
        bool completed = false;
        std::expected<std::string, AcpRpcError> outcome;
    };

    AcpClient(pid_t child_pid, int stdin_fd, int stdout_fd, int stderr_fd, AcpCallbacks callbacks);

    void startThreads();
    void readerLoop();
    void stderrLoop();
    void incomingRequestLoop();
    void handleStdoutLine(std::string_view line);
    void handleResponse(std::string_view raw_id, std::string_view line);
    void failAllPending(const std::string& reason);
    std::expected<void, std::string> writeLine(std::string_view line);
    void sendIncomingReply(std::string_view raw_id, const std::expected<std::string, AcpRpcError>& outcome);

    pid_t child_pid_ = -1;
    int stdin_fd_ = -1;
    int stdout_fd_ = -1;
    int stderr_fd_ = -1;
    AcpCallbacks callbacks_;

    mutable std::mutex write_mutex_;
    mutable std::mutex pending_mutex_;
    std::condition_variable pending_cv_;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::string, std::shared_ptr<PendingRequest>> pending_;
    bool closed_ = false;
    std::string close_reason_;

    mutable std::mutex stderr_mutex_;
    std::string stderr_tail_;

    std::mutex incoming_mutex_;
    std::condition_variable incoming_cv_;
    std::deque<AcpIncomingRequest> incoming_queue_;
    bool incoming_done_ = false;
    std::stop_source incoming_stop_;

    std::atomic<bool> shutting_down_{false};
    std::thread reader_thread_;
    std::thread stderr_thread_;
    std::thread incoming_thread_;
};

}  // namespace microgravity
