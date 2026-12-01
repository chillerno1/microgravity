// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "acp-client.h"

#include <fcntl.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigaction and kill here.
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "json.h"

namespace microgravity {

namespace {

constexpr std::size_t maximum_frame_bytes = std::size_t{16} * 1024 * 1024;
constexpr std::size_t maximum_stderr_tail_bytes = std::size_t{16} * 1024;
constexpr int method_not_found_code = -32601;
constexpr int internal_error_code = -32603;

std::string systemError(const std::string_view operation, const int error_number = errno) {
    return std::string(operation) + ": " + std::generic_category().message(error_number);
}

void ignoreSigpipeOnce() {
    static const bool ignored = [] {
        struct sigaction action = {};
        action.sa_handler = SIG_IGN;
        sigemptyset(&action.sa_mask);
        (void)sigaction(SIGPIPE, &action, nullptr);
        return true;
    }();
    (void)ignored;
}

class Pipe {
public:
    Pipe() = default;
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    Pipe(Pipe&& other) noexcept : fds_(std::exchange(other.fds_, {-1, -1})) {}
    Pipe& operator=(Pipe&& other) noexcept {
        if (this != &other) {
            closeAll();
            fds_ = std::exchange(other.fds_, {-1, -1});
        }
        return *this;
    }
    ~Pipe() { closeAll(); }

    std::expected<void, std::string> open() {
        if (::pipe(fds_.data()) != 0) {
            return std::unexpected(systemError("Could not create pipe"));
        }
        for (const int fd : fds_) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic.
            const int flags = ::fcntl(fd, F_GETFD);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic.
            if (flags < 0 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) != 0) {
                const int err = errno;
                closeAll();
                return std::unexpected(systemError("Could not configure pipe", err));
            }
        }
        return {};
    }

    [[nodiscard]] int readFd() const noexcept { return fds_[0]; }
    [[nodiscard]] int writeFd() const noexcept { return fds_[1]; }

    int releaseRead() noexcept { return std::exchange(fds_[0], -1); }
    int releaseWrite() noexcept { return std::exchange(fds_[1], -1); }

    void closeRead() noexcept {
        if (fds_[0] >= 0) ::close(std::exchange(fds_[0], -1));
    }
    void closeWrite() noexcept {
        if (fds_[1] >= 0) ::close(std::exchange(fds_[1], -1));
    }

private:
    void closeAll() noexcept {
        closeRead();
        closeWrite();
    }

    std::array<int, 2> fds_{-1, -1};
};

std::string trimStderrTail(const std::string_view text) {
    std::string_view view = text;
    while (!view.empty() && (view.back() == '\n' || view.back() == '\r' || view.back() == ' ')) {
        view.remove_suffix(1);
    }
    while (!view.empty() && (view.front() == '\n' || view.front() == '\r' || view.front() == ' ')) {
        view.remove_prefix(1);
    }
    constexpr std::size_t max_excerpt = 600;
    if (view.size() > max_excerpt) {
        view = view.substr(view.size() - max_excerpt);
    }
    return std::string(view);
}

std::string normalizeRawId(const std::string_view raw) {
    std::size_t start = 0;
    while (start < raw.size() && (raw[start] == ' ' || raw[start] == '\t')) ++start;
    std::size_t end = raw.size();
    while (end > start && (raw[end - 1] == ' ' || raw[end - 1] == '\t')) --end;
    return std::string(raw.substr(start, end - start));
}

bool waitForChildExit(const pid_t pid, const std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        int status = 0;
        const pid_t reaped = ::waitpid(pid, &status, WNOHANG);
        if (reaped == pid || (reaped < 0 && errno == ECHILD)) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private constructor called only by start().
AcpClient::AcpClient(const pid_t child_pid, const int stdin_fd, const int stdout_fd, const int stderr_fd,
                     AcpCallbacks callbacks)
    : child_pid_(child_pid),
      stdin_fd_(stdin_fd),
      stdout_fd_(stdout_fd),
      stderr_fd_(stderr_fd),
      callbacks_(std::move(callbacks)) {}

AcpClient::~AcpClient() { close(); }

std::expected<std::unique_ptr<AcpClient>, std::string> AcpClient::start(const AcpProcessConfig& config,
                                                                        AcpCallbacks callbacks) {
    if (config.command.empty()) {
        return std::unexpected("ACP command must not be empty");
    }
    ignoreSigpipeOnce();

    Pipe stdin_pipe;
    Pipe stdout_pipe;
    Pipe stderr_pipe;
    if (auto ok = stdin_pipe.open(); !ok) return std::unexpected(ok.error());
    if (auto ok = stdout_pipe.open(); !ok) return std::unexpected(ok.error());
    if (auto ok = stderr_pipe.open(); !ok) return std::unexpected(ok.error());

    // Build argv storage before fork() so the child does no heap allocation.
    std::vector<std::string> arg_storage;
    arg_storage.reserve(config.args.size() + 1);
    arg_storage.push_back(config.command);
    for (const std::string& arg : config.args) {
        arg_storage.push_back(arg);
    }
    std::vector<char*> argv;
    argv.reserve(arg_storage.size() + 1);
    for (std::string& arg : arg_storage) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    const char* cwd_cstr = config.working_directory.empty() ? nullptr : config.working_directory.c_str();

    const pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected(systemError("Could not spawn ACP subprocess"));
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        // Restore default signal mask and SIGPIPE in the child process so
        // SIGTERM during shutdown reaches it cleanly.
        sigset_t empty_mask{};
        sigemptyset(&empty_mask);
        (void)pthread_sigmask(SIG_SETMASK, &empty_mask, nullptr);
        struct sigaction default_action = {};
        default_action.sa_handler = SIG_DFL;
        sigemptyset(&default_action.sa_mask);
        (void)sigaction(SIGPIPE, &default_action, nullptr);

        if (::dup2(stdin_pipe.readFd(), STDIN_FILENO) < 0 || ::dup2(stdout_pipe.writeFd(), STDOUT_FILENO) < 0 ||
            ::dup2(stderr_pipe.writeFd(), STDERR_FILENO) < 0) {
            std::_Exit(126);
        }
        stdin_pipe.closeRead();
        stdin_pipe.closeWrite();
        stdout_pipe.closeRead();
        stdout_pipe.closeWrite();
        stderr_pipe.closeRead();
        stderr_pipe.closeWrite();

        if (cwd_cstr != nullptr && ::chdir(cwd_cstr) != 0) {
            const char* msg = "microgravity: could not change directory for ACP subprocess\n";
            [[maybe_unused]] const ssize_t ignored = ::write(STDERR_FILENO, msg, std::strlen(msg));
            std::_Exit(126);
        }

        ::execvp(argv[0], argv.data());
        const char* prefix = "microgravity: failed to execute ACP command '";
        const char* suffix = "': ensure Antigravity CLI (agy) is installed and on PATH\n";
        [[maybe_unused]] const ssize_t w1 = ::write(STDERR_FILENO, prefix, std::strlen(prefix));
        [[maybe_unused]] const ssize_t w2 = ::write(STDERR_FILENO, argv[0], std::strlen(argv[0]));
        [[maybe_unused]] const ssize_t w3 = ::write(STDERR_FILENO, suffix, std::strlen(suffix));
        std::_Exit(127);
    }

    stdin_pipe.closeRead();
    stdout_pipe.closeWrite();
    stderr_pipe.closeWrite();

    auto client = std::unique_ptr<AcpClient>(new AcpClient(pid, stdin_pipe.releaseWrite(), stdout_pipe.releaseRead(),
                                                           stderr_pipe.releaseRead(), std::move(callbacks)));
    client->startThreads();
    return client;
}

void AcpClient::startThreads() {
    stderr_thread_ = std::thread([this] { stderrLoop(); });
    incoming_thread_ = std::thread([this] { incomingRequestLoop(); });
    reader_thread_ = std::thread([this] { readerLoop(); });
}

void AcpClient::stderrLoop() {
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t count = ::read(stderr_fd_, buffer.data(), buffer.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (count == 0) break;

        const std::string_view chunk(buffer.data(), static_cast<std::size_t>(count));
        {
            const std::lock_guard lock(stderr_mutex_);
            stderr_tail_.append(chunk);
            if (stderr_tail_.size() > maximum_stderr_tail_bytes) {
                stderr_tail_.erase(0, stderr_tail_.size() - maximum_stderr_tail_bytes);
            }
        }
        if (callbacks_.on_stderr) {
            try {
                callbacks_.on_stderr(chunk);
                // NOLINTNEXTLINE(bugprone-empty-catch): stderr callbacks are observational only.
            } catch (...) {}
        }
    }
}

void AcpClient::incomingRequestLoop() {
    for (;;) {
        AcpIncomingRequest incoming;
        {
            std::unique_lock lock(incoming_mutex_);
            incoming_cv_.wait(lock, [this] { return incoming_done_ || !incoming_queue_.empty(); });
            if (incoming_done_ && incoming_queue_.empty()) {
                return;
            }
            incoming = std::move(incoming_queue_.front());
            incoming_queue_.pop_front();
        }

        std::expected<std::string, AcpRpcError> outcome;
        if (!callbacks_.on_request) {
            outcome = std::unexpected(AcpRpcError{
                .code = method_not_found_code,
                .message = "Method not supported by client: " + incoming.method,
            });
        } else {
            try {
                outcome = callbacks_.on_request(incoming, incoming_stop_.get_token());
            } catch (const std::exception& error) {
                outcome = std::unexpected(AcpRpcError{
                    .code = internal_error_code,
                    .message = error.what(),
                });
            } catch (...) {
                outcome = std::unexpected(AcpRpcError{
                    .code = internal_error_code,
                    .message = "Unexpected error handling ACP request",
                });
            }
        }
        if (!shutting_down_.load(std::memory_order_relaxed)) {
            sendIncomingReply(incoming.raw_id, outcome);
        }
    }
}

void AcpClient::sendIncomingReply(const std::string_view raw_id,
                                  const std::expected<std::string, AcpRpcError>& outcome) {
    std::string reply = R"({"jsonrpc":"2.0","id":)";
    reply += raw_id;
    if (outcome) {
        reply += R"(,"result":)";
        reply += outcome->empty() ? std::string_view("{}") : std::string_view(*outcome);
    } else {
        reply += R"(,"error":{"code":)";
        reply += std::to_string(outcome.error().code);
        reply += R"(,"message":)";
        json::appendJsonString(reply, outcome.error().message);
        reply += '}';
    }
    reply += '}';
    const auto sent = writeLine(reply);
    (void)sent;
}

void AcpClient::readerLoop() {
    std::string buffer;
    std::array<char, 8192> chunk{};
    bool overflow = false;

    for (;;) {
        const ssize_t count = ::read(stdout_fd_, chunk.data(), chunk.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            failAllPending(systemError("ACP stdout read failed"));
            return;
        }
        if (count == 0) {
            if (!buffer.empty() && !overflow) {
                handleStdoutLine(buffer);
            }
            std::string reason = "ACP agent process closed its output stream";
            const std::string tail = trimStderrTail(stderrTail());
            if (!tail.empty()) {
                reason += ": " + tail;
            }
            failAllPending(reason);
            return;
        }

        const std::string_view incoming(chunk.data(), static_cast<std::size_t>(count));
        std::size_t start = 0;
        while (start < incoming.size()) {
            const std::size_t newline = incoming.find('\n', start);
            if (newline == std::string_view::npos) {
                const std::string_view piece = incoming.substr(start);
                if (!overflow) {
                    if (buffer.size() + piece.size() > maximum_frame_bytes) {
                        buffer.clear();
                        overflow = true;
                    } else {
                        buffer.append(piece);
                    }
                }
                break;
            }
            const std::string_view piece = incoming.substr(start, newline - start);
            if (!overflow && buffer.size() + piece.size() <= maximum_frame_bytes) {
                buffer.append(piece);
                if (!buffer.empty() && buffer.back() == '\r') {
                    buffer.pop_back();
                }
                handleStdoutLine(buffer);
            }
            buffer.clear();
            overflow = false;
            start = newline + 1;
        }
    }
}

void AcpClient::handleStdoutLine(const std::string_view line) {
    std::size_t pos = 0;
    json::skipWhitespace(line, pos);
    if (pos == line.size() || line[pos] != '{') {
        // Ignore stray non-JSON diagnostic lines written to stdout.
        return;
    }

    auto id_member = json::findJsonMember(line, "id");
    auto method_member = json::nullableJsonStringMember(line, "method");
    if (!id_member || !method_member) {
        return;
    }

    const bool has_id = id_member->has_value() && **id_member != "null";
    const bool has_method = method_member->has_value();

    if (has_id && !has_method) {
        handleResponse(normalizeRawId(**id_member), line);
        return;
    }

    if (has_method) {
        auto params_member = json::findJsonMember(line, "params");
        const std::string_view params = (params_member && *params_member) ? **params_member : std::string_view("{}");
        if (has_id) {
            {
                const std::lock_guard lock(incoming_mutex_);
                incoming_queue_.push_back({
                    .raw_id = normalizeRawId(**id_member),
                    .method = std::move(**method_member),
                    .params = std::string(params),
                });
            }
            incoming_cv_.notify_one();
        } else if (callbacks_.on_notification) {
            try {
                callbacks_.on_notification(**method_member, params);
                // NOLINTNEXTLINE(bugprone-empty-catch): notification consumers must not kill readerLoop.
            } catch (...) {}
        }
    }
}

void AcpClient::handleResponse(const std::string_view raw_id, const std::string_view line) {
    std::shared_ptr<PendingRequest> slot;
    {
        const std::lock_guard lock(pending_mutex_);
        const auto found = pending_.find(std::string(raw_id));
        if (found == pending_.end()) {
            return;
        }
        slot = std::move(found->second);
        pending_.erase(found);
    }

    auto error_member = json::findJsonMember(line, "error");
    if (error_member && *error_member && **error_member != "null") {
        const std::string_view err_obj = **error_member;
        auto code = json::jsonIntMember(err_obj, "code");
        auto message = json::nullableJsonStringMember(err_obj, "message");
        auto data = json::findJsonMember(err_obj, "data");
        AcpRpcError err{
            .code = (code && *code) ? static_cast<int>(**code) : internal_error_code,
            .message = (message && *message) ? std::move(**message) : std::string("ACP request failed"),
            .data = (data && *data && **data != "null") ? std::string(**data) : std::string(),
            .transport_error = false,
        };
        {
            const std::lock_guard lock(pending_mutex_);
            slot->outcome = std::unexpected(std::move(err));
            slot->completed = true;
        }
        pending_cv_.notify_all();
        return;
    }

    auto result_member = json::findJsonMember(line, "result");
    std::string result_json =
        (result_member && *result_member && **result_member != "null") ? std::string(**result_member) : "{}";
    {
        const std::lock_guard lock(pending_mutex_);
        slot->outcome = std::move(result_json);
        slot->completed = true;
    }
    pending_cv_.notify_all();
}

void AcpClient::failAllPending(const std::string& reason) {
    {
        const std::lock_guard lock(pending_mutex_);
        closed_ = true;
        if (close_reason_.empty()) {
            close_reason_ = reason;
        }
        for (auto& [id, slot] : pending_) {
            slot->outcome = std::unexpected(AcpRpcError{
                .code = 0,
                .message = close_reason_,
                .data = {},
                .transport_error = true,
            });
            slot->completed = true;
        }
        pending_.clear();
    }
    pending_cv_.notify_all();
}

std::expected<void, std::string> AcpClient::writeLine(const std::string_view line) {
    const std::lock_guard lock(write_mutex_);
    if (stdin_fd_ < 0) {
        return std::unexpected("ACP connection is closed");
    }

    std::string framed;
    framed.reserve(line.size() + 1);
    framed.append(line);
    framed.push_back('\n');

    std::string_view remaining(framed);
    while (!remaining.empty()) {
        const ssize_t count = ::write(stdin_fd_, remaining.data(), remaining.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(systemError("Could not write to ACP subprocess"));
        }
        remaining.remove_prefix(static_cast<std::size_t>(count));
    }
    return {};
}

std::expected<std::string, AcpRpcError> AcpClient::request(const std::string_view method,
                                                           const std::string_view params_json,
                                                           const std::chrono::milliseconds timeout,
                                                           std::stop_token stop_token, const bool abort_on_stop) {
    std::string id_string;
    auto slot = std::make_shared<PendingRequest>();
    {
        const std::lock_guard lock(pending_mutex_);
        if (closed_) {
            return std::unexpected(AcpRpcError{
                .code = 0,
                .message = close_reason_.empty() ? "ACP connection is closed" : close_reason_,
                .data = {},
                .transport_error = true,
            });
        }
        id_string = std::to_string(next_id_++);
        pending_.emplace(id_string, slot);
    }

    std::string payload = R"({"jsonrpc":"2.0","id":)";
    payload += id_string;
    payload += R"(,"method":)";
    json::appendJsonString(payload, method);
    payload += R"(,"params":)";
    payload += params_json.empty() ? std::string_view("{}") : params_json;
    payload += '}';

    if (auto sent = writeLine(payload); !sent) {
        {
            const std::lock_guard lock(pending_mutex_);
            pending_.erase(id_string);
        }
        return std::unexpected(AcpRpcError{
            .code = 0,
            .message = std::move(sent.error()),
            .data = {},
            .transport_error = true,
        });
    }

    const std::stop_callback stop_wake(stop_token, [this, abort_on_stop] {
        if (abort_on_stop) {
            pending_cv_.notify_all();
        }
    });

    std::unique_lock lock(pending_mutex_);
    const auto ready = [&] { return slot->completed || (abort_on_stop && stop_token.stop_requested()); };
    if (timeout.count() > 0) {
        if (!pending_cv_.wait_for(lock, timeout, ready)) {
            pending_.erase(id_string);
            return std::unexpected(AcpRpcError{
                .code = 0,
                .message = "ACP request '" + std::string(method) + "' timed out",
                .data = {},
                .transport_error = true,
            });
        }
    } else {
        pending_cv_.wait(lock, ready);
    }

    if (!slot->completed) {
        pending_.erase(id_string);
        return std::unexpected(AcpRpcError{
            .code = 0,
            .message = "ACP request '" + std::string(method) + "' was cancelled",
            .data = {},
            .transport_error = true,
        });
    }
    return std::move(slot->outcome);
}

std::expected<void, std::string> AcpClient::notify(const std::string_view method, const std::string_view params_json) {
    std::string payload = R"({"jsonrpc":"2.0","method":)";
    json::appendJsonString(payload, method);
    payload += R"(,"params":)";
    payload += params_json.empty() ? std::string_view("{}") : params_json;
    payload += '}';
    return writeLine(payload);
}

void AcpClient::close() noexcept {
    if (shutting_down_.exchange(true)) {
        return;
    }

    incoming_stop_.request_stop();
    {
        const std::lock_guard lock(incoming_mutex_);
        incoming_done_ = true;
    }
    incoming_cv_.notify_all();

    {
        const std::lock_guard lock(write_mutex_);
        if (stdin_fd_ >= 0) {
            ::close(std::exchange(stdin_fd_, -1));
        }
    }

    if (child_pid_ > 0) {
        if (!waitForChildExit(child_pid_, std::chrono::milliseconds(300))) {
            (void)::kill(-child_pid_, SIGTERM);
            if (!waitForChildExit(child_pid_, std::chrono::milliseconds(700))) {
                (void)::kill(-child_pid_, SIGKILL);
                int status = 0;
                while (::waitpid(child_pid_, &status, 0) < 0 && errno == EINTR) {}
            }
        }
        child_pid_ = -1;
    }

    if (reader_thread_.joinable()) reader_thread_.join();
    if (stderr_thread_.joinable()) stderr_thread_.join();
    if (incoming_thread_.joinable()) incoming_thread_.join();

    if (stdout_fd_ >= 0) ::close(std::exchange(stdout_fd_, -1));
    if (stderr_fd_ >= 0) ::close(std::exchange(stderr_fd_, -1));

    failAllPending("ACP connection closed");
}

bool AcpClient::isClosed() const noexcept {
    const std::lock_guard lock(pending_mutex_);
    return closed_;
}

std::string AcpClient::stderrTail() const {
    const std::lock_guard lock(stderr_mutex_);
    return stderr_tail_;
}

}  // namespace microgravity
