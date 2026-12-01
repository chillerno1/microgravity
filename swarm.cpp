// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "swarm.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares pthread_sigmask/kill here.
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "api.h"
#include "codemode.h"
#include "conversation.h"
#include "event-emitter.h"
#include "json.h"

namespace microgravity {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_workers_hard_cap = 8;
constexpr std::size_t max_board_messages_kept = 500;
constexpr std::size_t max_summary_chars = 240;
constexpr std::size_t max_ipc_message_bytes = std::size_t{2} * 1024 * 1024;
constexpr long default_wait_timeout_ms = 60000;
constexpr long max_wait_timeout_ms = 300000;
constexpr long git_command_timeout_ms = 60000;
constexpr std::string_view mcp_default_protocol_version = "2025-03-26";
constexpr std::string_view server_version = "0.1.0";

std::string makeShortId() {
    std::array<unsigned char, 4> bytes{};
    std::random_device rng;
    for (unsigned char& b : bytes) b = static_cast<unsigned char>(rng());
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out;
    out.reserve(8);
    for (const unsigned char b : bytes) {
        out += hex[b >> 4U];
        out += hex[b & 0x0fU];
    }
    return out;
}

std::string utcTimestamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
    (void)gmtime_r(&now, &utc);
    std::array<char, 32> buf{};
    const std::size_t n = std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buf.data(), n);
}

std::string trimAscii(std::string_view text) {
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::string compactSummary(const std::string_view text) {
    std::string out;
    out.reserve(std::min(text.size(), max_summary_chars + 4));
    bool prev_space = false;
    for (const char ch : text) {
        const bool is_space = (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ');
        if (is_space) {
            if (!out.empty() && !prev_space) out.push_back(' ');
            prev_space = true;
        } else {
            out.push_back(ch);
            prev_space = false;
        }
        if (out.size() >= max_summary_chars) {
            out.resize(max_summary_chars);
            out += "...";
            break;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool isValidWorkerName(const std::string_view name) noexcept {
    if (name.empty() || name.size() > 24) return false;
    if (name == "all" || name == "coordinator" || name == "user" || name == "board") return false;
    if (name.starts_with("coordinator-")) return false;
    const auto first = static_cast<unsigned char>(name.front());
    const bool valid_first = (first >= 'a' && first <= 'z') || (first >= '0' && first <= '9');
    if (!valid_first) return false;
    return std::ranges::all_of(name, [](const char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

struct GitResult {
    int exit_code = 0;
    std::string output;
};

std::expected<GitResult, std::string> runGit(const std::string& cwd, const std::vector<std::string>& args) {
    std::array<int, 2> pipe_fds{-1, -1};
    if (::pipe(pipe_fds.data()) != 0) {
        return std::unexpected("pipe() failed: " + std::generic_category().message(errno));
    }

    const auto start = std::chrono::steady_clock::now();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved_errno = errno;
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return std::unexpected("fork() failed: " + std::generic_category().message(saved_errno));
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        sigset_t empty{};
        sigemptyset(&empty);
        (void)pthread_sigmask(SIG_SETMASK, &empty, nullptr);
        (void)::signal(SIGPIPE, SIG_DFL);

        ::close(pipe_fds[0]);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open() is variadic by specification.
        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        (void)::dup2(pipe_fds[1], STDOUT_FILENO);
        (void)::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[1]);

        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            std::_Exit(126);
        }

        std::vector<std::string> storage;
        storage.reserve(args.size() + 1);
        storage.emplace_back("git");
        for (const std::string& arg : args) storage.push_back(arg);
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (std::string& item : storage) argv.push_back(item.data());
        argv.push_back(nullptr);
        ::execvp("git", argv.data());
        std::_Exit(127);
    }

    ::close(pipe_fds[1]);
    const int fd = pipe_fds[0];
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl() is variadic by specification.
    const int flags = ::fcntl(fd, F_GETFL, 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl() is variadic by specification.
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    const auto deadline = start + std::chrono::milliseconds(git_command_timeout_ms);
    std::string output;
    bool pipe_open = true;
    bool reaped = false;
    int status = 0;
    std::array<char, 4096> buf{};

    while (pipe_open || !reaped) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            (void)::kill(-pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            ::close(fd);
            return std::unexpected("git command timed out");
        }
        if (pipe_open) {
            pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, 50);
            if (ready > 0) {
                for (;;) {
                    const ssize_t n = ::read(fd, buf.data(), buf.size());
                    if (n > 0) {
                        if (output.size() < 65536) {
                            output.append(buf.data(), static_cast<std::size_t>(n));
                        }
                        continue;
                    }
                    const bool would_block = errno == EAGAIN || errno == EINTR
#if EWOULDBLOCK != EAGAIN
                                             || errno == EWOULDBLOCK
#endif
                        ;
                    if (n == 0 || !would_block) pipe_open = false;
                    break;
                }
            } else if (ready < 0 && errno != EINTR) {
                pipe_open = false;
            }
        }
        if (!reaped) {
            const pid_t got = ::waitpid(pid, &status, pipe_open ? WNOHANG : 0);
            if (got == pid || (got < 0 && errno != EINTR)) reaped = true;
        }
    }
    ::close(fd);
    if (!reaped) {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    int code = 1;
    if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
    }
    return GitResult{.exit_code = code, .output = trimAscii(output)};
}

std::expected<void, std::string> writeAllFd(const int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected("write() failed: " + std::generic_category().message(errno));
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

std::expected<std::string, std::string> readLineFd(const int fd, const std::atomic<bool>* stop_flag = nullptr) {
    std::string line;
    std::array<char, 4096> buf{};
    for (;;) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        const int ready = ::poll(&pfd, 1, 50);
        if (ready == 0) {
            if (stop_flag != nullptr && stop_flag->load(std::memory_order_relaxed)) {
                return std::unexpected("Socket closed during shutdown");
            }
            continue;
        }
        if (ready < 0) {
            if (errno == EINTR) continue;
            return std::unexpected("poll() failed: " + std::generic_category().message(errno));
        }
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n == 0) {
            if (!line.empty()) return line;
            return std::unexpected("Unexpected EOF on swarm socket");
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected("read() failed: " + std::generic_category().message(errno));
        }
        for (const char ch : std::span<const char>(buf.data(), static_cast<std::size_t>(n))) {
            if (ch == '\n') return line;
            line.push_back(ch);
            if (line.size() > max_ipc_message_bytes) {
                return std::unexpected("Swarm IPC message exceeds size limit");
            }
        }
    }
}

bool copySunPath(sockaddr_un& addr, const std::string_view path) {
    const std::span<char> dest(addr.sun_path);
    if (path.size() >= dest.size()) return false;
    std::ranges::fill(dest, '\0');
    std::ranges::copy(path, dest.begin());
    return true;
}

struct ToolOutcome {
    bool ok = true;
    std::string text;
};

std::string buildWorkerInstructions(const std::string_view worker_name, const std::string_view workspace_mode,
                                    const std::string_view branch) {
    std::string text =
        "You are worker '" + std::string(worker_name) +
        "' in a MicroGravity swarm coordinated by '@coordinator'. "
        "Use `swarm_read` to inspect the shared message board and `swarm_post` (with `to: \"@coordinator\"` "
        "or `\"@all\"`) to report results, blockers, or handoffs concisely. "
        "Stay focused on your assigned scope and avoid modifying files outside your task.";
    if (workspace_mode == "worktree" && !branch.empty()) {
        text += " You are running in an isolated git worktree on branch '" + std::string(branch) +
                "'. Commit your finished changes on this branch before reporting done (or leave them cleanly staged; "
                "the coordinator will land your branch with `swarm_merge`).";
    }
    return text;
}

std::string formatBoardMessageLine(const SwarmBoardMessage& msg) {
    std::string line = "#" + std::to_string(msg.seq) + " [" + msg.from + " -> " + msg.to + "] " + msg.text;
    return line;
}

}  // namespace

std::string_view swarmWorkerStateName(const SwarmWorkerState state) noexcept {
    switch (state) {
        case SwarmWorkerState::Working: return "working";
        case SwarmWorkerState::Waiting: return "waiting";
        case SwarmWorkerState::Failed: return "failed";
        case SwarmWorkerState::Killed: return "killed";
    }
    return "waiting";
}

struct SwarmManager::Impl {
    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    struct ClientTask {
        std::atomic<bool> done{false};
        std::thread thread;
    };

    struct Worker {
        std::string name;
        std::string model;
        std::string effort;
        std::string workspace;
        std::string working_directory;
        std::string branch;
        std::string current_tool;
        std::string last_summary;
        SwarmWorkerState state = SwarmWorkerState::Working;
        bool merged = false;
        bool posted_this_turn = false;
        bool stop_requested = false;
        std::uint64_t last_seen_seq = 0;

        std::mutex queue_mutex;
        std::condition_variable queue_cv;
        std::deque<std::string> pending_prompts;

        std::unique_ptr<GravityEventEmitter> emitter;
        std::unique_ptr<GravityApi> api;
        std::thread thread;
    };

    SwarmOptions options;
    std::string swarm_id;
    std::string primary_cwd;
    std::string git_root;
    fs::path swarm_dir;
    fs::path board_path;
    std::string socket_path;
    int listen_fd = -1;

    mutable std::mutex mutex;
    std::condition_variable state_cv;
    std::atomic<bool> stopping{false};
    std::uint64_t next_seq = 0;
    std::vector<SwarmBoardMessage> board;
    std::vector<std::shared_ptr<Worker>> workers;

    std::thread accept_thread;
    std::mutex client_threads_mutex;
    std::vector<std::unique_ptr<ClientTask>> client_threads;

    void notifyChange() {
        state_cv.notify_all();
        if (options.on_state_change) {
            options.on_state_change();
        }
    }

    McpStdioServerConfig mcpConfigFor(const std::string_view member) const {
        const std::string exe = options.base_config.code_mode_command.empty() ? selfExecutablePath()
                                                                              : options.base_config.code_mode_command;
        return {
            .name = "swarm",
            .command = exe,
            .args = {"mcp-swarm", "--socket", socket_path, "--member", std::string(member)},
        };
    }

    std::shared_ptr<Worker> findWorkerLocked(const std::string_view name) const {
        for (const std::shared_ptr<Worker>& w : workers) {
            if (w->name == name) return w;
        }
        return nullptr;
    }

    SwarmBoardMessage appendBoardLocked(const std::string_view from, const std::string_view to,
                                        const std::string_view text) {
        SwarmBoardMessage msg{
            .seq = ++next_seq,
            .timestamp = utcTimestamp(),
            .from = std::string(from),
            .to = std::string(to),
            .text = std::string(text),
        };
        board.push_back(msg);
        if (board.size() > max_board_messages_kept) {
            board.erase(board.begin());
        }
        std::ofstream out(board_path, std::ios::binary | std::ios::app);
        if (out) {
            std::string json_line = R"({"seq":)" + std::to_string(msg.seq) + R"(,"at":)";
            json::appendJsonString(json_line, msg.timestamp);
            json_line += R"(,"from":)";
            json::appendJsonString(json_line, msg.from);
            json_line += R"(,"to":)";
            json::appendJsonString(json_line, msg.to);
            json_line += R"(,"text":)";
            json::appendJsonString(json_line, msg.text);
            json_line += "}\n";
            out << json_line;
        }
        return msg;
    }

    std::string formatRosterAndBoardLocked(const std::uint64_t since, const std::size_t limit) const {
        std::string out = "Swarm " + swarm_id + " roster:\n";
        if (workers.empty()) {
            out += "  (no workers spawned yet)\n";
        } else {
            for (const std::shared_ptr<Worker>& w : workers) {
                out += "  - " + w->name + " [" + std::string(swarmWorkerStateName(w->state)) + "]";
                if (!w->model.empty()) out += " model=" + w->model;
                out += " ws=" + w->workspace;
                if (!w->branch.empty()) out += " branch=" + w->branch;
                if (w->merged) out += " (merged)";
                if (w->state == SwarmWorkerState::Working && !w->current_tool.empty()) {
                    out += " tool=" + w->current_tool;
                } else if (!w->last_summary.empty()) {
                    out += " — " + w->last_summary;
                }
                out += '\n';
            }
        }

        std::vector<const SwarmBoardMessage*> matching;
        for (const SwarmBoardMessage& msg : board) {
            if (msg.seq > since) matching.push_back(&msg);
        }
        const std::size_t start = matching.size() > limit ? matching.size() - limit : 0;
        out += "\nBoard (" + std::to_string(matching.size() - start) + " message(s) after seq " +
               std::to_string(since) + "):\n";
        if (start == matching.size()) {
            out += "  (no new messages)\n";
        } else {
            for (std::size_t idx = start; idx < matching.size(); ++idx) {
                out += "  " + formatBoardMessageLine(*matching[idx]) + "\n";
            }
        }
        return out;
    }

    static void wakeWorker(const std::shared_ptr<Worker>& worker, std::string prompt) {
        {
            const std::lock_guard qlock(worker->queue_mutex);
            if (worker->stop_requested) return;
            worker->pending_prompts.push_back(std::move(prompt));
        }
        worker->queue_cv.notify_one();
    }

    void workerLoop(const std::shared_ptr<Worker>& worker) {
        for (;;) {
            std::string prompt;
            {
                std::unique_lock qlock(worker->queue_mutex);
                worker->queue_cv.wait(qlock,
                                      [&] { return worker->stop_requested || !worker->pending_prompts.empty(); });
                if (worker->stop_requested) break;
                prompt = std::move(worker->pending_prompts.front());
                worker->pending_prompts.pop_front();
            }

            {
                const std::lock_guard lock(mutex);
                if (worker->state == SwarmWorkerState::Killed) break;
                worker->state = SwarmWorkerState::Working;
                worker->current_tool.clear();
                worker->posted_this_turn = false;
            }
            notifyChange();

            auto result = worker->api->sendUserMessage(prompt);

            {
                const std::lock_guard lock(mutex);
                if (worker->state == SwarmWorkerState::Killed) break;
                bool has_more = false;
                {
                    const std::lock_guard qlock(worker->queue_mutex);
                    has_more = !worker->stop_requested && !worker->pending_prompts.empty();
                }
                worker->current_tool.clear();
                if (result) {
                    const std::string reply = trimAscii(result->text);
                    worker->last_summary = reply.empty() ? std::string("turn completed") : compactSummary(reply);
                    worker->state = has_more ? SwarmWorkerState::Working : SwarmWorkerState::Waiting;
                    if (const std::string active_model = worker->api->model(); !active_model.empty()) {
                        worker->model = active_model;
                    }
                    if (!worker->posted_this_turn && !reply.empty()) {
                        const SwarmBoardMessage posted = appendBoardLocked(worker->name, "@coordinator", reply);
                        worker->last_seen_seq = posted.seq;
                    }
                } else {
                    worker->last_summary = compactSummary(result.error());
                    worker->state = has_more ? SwarmWorkerState::Working : SwarmWorkerState::Failed;
                    if (!worker->posted_this_turn) {
                        const SwarmBoardMessage posted =
                            appendBoardLocked(worker->name, "@coordinator", "Error: " + result.error());
                        worker->last_seen_seq = posted.seq;
                    }
                }
            }
            notifyChange();
        }
    }

    ToolOutcome toolSpawn(const std::string_view member, const std::string_view args_json) {
        if (member != "coordinator") {
            return {.ok = false, .text = "Only coordinator may call swarm_spawn"};
        }
        auto name = json::requiredJsonString(args_json, "name");
        if (!name) return {.ok = false, .text = name.error()};
        if (!isValidWorkerName(*name)) {
            return {.ok = false,
                    .text = "Invalid worker name '" + *name +
                            "' (use 1-24 lowercase a-z/0-9/-/_ chars; not coordinator/all/board/user)"};
        }
        auto brief = json::requiredJsonString(args_json, "brief");
        if (!brief) return {.ok = false, .text = brief.error()};
        if (trimAscii(*brief).empty()) return {.ok = false, .text = "Worker brief cannot be empty"};

        auto model_opt = json::nullableJsonStringMember(args_json, "model");
        if (!model_opt) return {.ok = false, .text = model_opt.error()};
        auto effort_opt = json::nullableJsonStringMember(args_json, "effort");
        if (!effort_opt) return {.ok = false, .text = effort_opt.error()};
        auto ws_opt = json::nullableJsonStringMember(args_json, "workspace");
        if (!ws_opt) return {.ok = false, .text = ws_opt.error()};

        const std::string workspace = (*ws_opt && !(*ws_opt)->empty()) ? **ws_opt : std::string("inherit");
        if (workspace != "inherit" && workspace != "worktree") {
            return {.ok = false, .text = "Invalid workspace '" + workspace + "' (expected 'inherit' or 'worktree')"};
        }

        const std::size_t max_workers = std::clamp<std::size_t>(options.max_workers, 1, max_workers_hard_cap);
        {
            const std::lock_guard lock(mutex);
            if (stopping.load(std::memory_order_relaxed)) {
                return {.ok = false, .text = "Swarm is shutting down"};
            }
            if (findWorkerLocked(*name) != nullptr) {
                return {.ok = false, .text = "Worker '" + *name + "' already exists"};
            }
            std::size_t active_count = 0;
            for (const std::shared_ptr<Worker>& w : workers) {
                if (w->state != SwarmWorkerState::Killed) ++active_count;
            }
            if (active_count >= max_workers) {
                return {.ok = false,
                        .text = "Worker limit reached (" + std::to_string(max_workers) +
                                " active workers); kill a finished worker first"};
            }
        }

        std::string worker_cwd = primary_cwd;
        std::string branch;
        if (workspace == "worktree") {
            if (git_root.empty()) {
                return {.ok = false, .text = "workspace='worktree' requires a git repository"};
            }
            branch = "swarm/" + swarm_id + "/" + *name;
            const fs::path wt_dir = swarm_dir / "worktrees" / *name;
            std::error_code ec;
            fs::create_directories(wt_dir.parent_path(), ec);
            auto added = runGit(git_root, {"worktree", "add", "-b", branch, wt_dir.string(), "HEAD"});
            if (!added) return {.ok = false, .text = "Failed creating git worktree: " + added.error()};
            if (added->exit_code != 0) {
                return {.ok = false, .text = "git worktree add failed: " + added->output};
            }
            worker_cwd = wt_dir.string();
        }

        const auto worker = std::make_shared<Worker>();
        worker->name = *name;
        worker->model = (*model_opt && !(*model_opt)->empty()) ? **model_opt : options.base_config.model;
        worker->effort = (*effort_opt && !(*effort_opt)->empty()) ? **effort_opt : options.base_config.reasoning_effort;
        worker->workspace = workspace;
        worker->working_directory = worker_cwd;
        worker->branch = branch;
        worker->state = SwarmWorkerState::Working;

        GravityApiConfig cfg = options.base_config;
        cfg.working_directory = worker_cwd;
        cfg.model = worker->model;
        cfg.reasoning_effort = worker->effort;
        cfg.auto_approve_permissions = true;  // Workers auto-approve inside their assigned workspace/worktree.
        cfg.permission_handler = {};
        cfg.resume_session_id.reset();
        cfg.resume_conversation.reset();
        cfg.extra_mcp_servers = {mcpConfigFor(worker->name)};
        cfg.extra_system_prompt = buildWorkerInstructions(worker->name, workspace, branch);

        const std::weak_ptr<Worker> weak_worker = worker;
        worker->emitter = std::make_unique<GravityEventEmitter>([this, weak_worker](const GravityEvent& event) {
            if (const auto locked = weak_worker.lock()) {
                if (event.type == GravityEventType::ToolStarted) {
                    const std::lock_guard lock(mutex);
                    locked->current_tool = event.tool_name;
                    notifyChange();
                } else if (event.type == GravityEventType::ToolFinished) {
                    const std::lock_guard lock(mutex);
                    locked->current_tool.clear();
                    notifyChange();
                }
                if (options.on_worker_event) {
                    options.on_worker_event(locked->name, event);
                }
            }
        });
        worker->api = std::make_unique<GravityApi>(std::move(cfg), *worker->emitter);

        SwarmBoardMessage initial_post;
        {
            const std::lock_guard lock(mutex);
            if (stopping.load(std::memory_order_relaxed)) {
                return {.ok = false, .text = "Swarm is shutting down"};
            }
            initial_post = appendBoardLocked("coordinator", "@" + worker->name, *brief);
            worker->last_seen_seq = initial_post.seq;
            workers.push_back(worker);
        }

        const std::string initial_prompt =
            "Assignment from @coordinator (board #" + std::to_string(initial_post.seq) + "):\n\n" + *brief;
        worker->thread = std::thread([this, worker] { workerLoop(worker); });
        wakeWorker(worker, initial_prompt);
        notifyChange();

        std::string reply = "Spawned worker '" + worker->name + "' [working] ws=" + workspace;
        if (!branch.empty()) reply += " branch=" + branch;
        reply += " cwd=" + worker_cwd;
        return {.ok = true, .text = std::move(reply)};
    }

    ToolOutcome toolPost(const std::string_view member, const std::string_view args_json) {
        auto to_opt = json::nullableJsonStringMember(args_json, "to");
        if (!to_opt) return {.ok = false, .text = to_opt.error()};
        auto msg = json::requiredJsonString(args_json, "message");
        if (!msg) return {.ok = false, .text = msg.error()};
        if (trimAscii(*msg).empty()) return {.ok = false, .text = "Board message cannot be empty"};

        std::string target = (*to_opt && !(*to_opt)->empty()) ? **to_opt : std::string("@all");
        if (!target.starts_with('@')) target = "@" + target;
        const std::string_view target_name = std::string_view(target).substr(1);

        std::string delivered;
        SwarmBoardMessage posted;
        {
            const std::lock_guard lock(mutex);
            if (const std::shared_ptr<Worker> sender = findWorkerLocked(member)) {
                sender->posted_this_turn = true;
            }
            if (target_name != "all" && target_name != "coordinator" && findWorkerLocked(target_name) == nullptr) {
                return {.ok = false, .text = "Unknown swarm recipient '" + target + "'"};
            }
            posted = appendBoardLocked(member, target, *msg);

            for (const std::shared_ptr<Worker>& w : workers) {
                if (w->state == SwarmWorkerState::Killed || w->name == member) continue;
                if (target_name == "all" || target_name == w->name) {
                    std::string delta = "New swarm board message(s):\n";
                    for (const SwarmBoardMessage& entry : board) {
                        if (entry.seq > w->last_seen_seq) {
                            delta += "  " + formatBoardMessageLine(entry) + "\n";
                        }
                    }
                    w->last_seen_seq = posted.seq;
                    w->state = SwarmWorkerState::Working;
                    wakeWorker(w, std::move(delta));
                    if (!delivered.empty()) delivered += ", ";
                    delivered += w->name;
                }
            }
        }
        notifyChange();

        std::string reply = "Posted #" + std::to_string(posted.seq) + " to " + target;
        if (!delivered.empty()) reply += " (woke: " + delivered + ")";
        return {.ok = true, .text = std::move(reply)};
    }

    ToolOutcome toolRead(const std::string_view args_json) {
        auto since_opt = json::jsonUnsignedMember(args_json, "since");
        if (!since_opt) return {.ok = false, .text = since_opt.error()};
        auto limit_opt = json::jsonUnsignedMember(args_json, "limit");
        if (!limit_opt) return {.ok = false, .text = limit_opt.error()};

        const std::uint64_t since = since_opt->value_or(0);
        const std::uint64_t raw_limit = std::clamp<std::uint64_t>(limit_opt->value_or(30), 1, 100);
        const std::size_t limit = raw_limit;

        const std::lock_guard lock(mutex);
        return {.ok = true, .text = formatRosterAndBoardLocked(since, limit)};
    }

    ToolOutcome toolWait(const std::string_view member, const std::string_view args_json) {
        if (member != "coordinator") {
            return {.ok = false, .text = "Only coordinator may call swarm_wait"};
        }
        auto all_opt = json::jsonBoolMember(args_json, "all");
        if (!all_opt) return {.ok = false, .text = all_opt.error()};
        auto timeout_opt = json::jsonIntMember(args_json, "timeout_ms");
        if (!timeout_opt) return {.ok = false, .text = timeout_opt.error()};
        auto since_opt = json::jsonUnsignedMember(args_json, "since");
        if (!since_opt) return {.ok = false, .text = since_opt.error()};

        std::vector<std::string> filter_names;
        auto names_member = json::findJsonMember(args_json, "names");
        if (!names_member) return {.ok = false, .text = names_member.error()};
        if (*names_member && **names_member != "null") {
            auto elems = json::jsonArrayElements(**names_member);
            if (!elems) return {.ok = false, .text = "Invalid 'names' array: " + elems.error()};
            for (const std::string_view item : *elems) {
                auto parsed = json::string(item);
                if (!parsed) return {.ok = false, .text = "'names' elements must be strings"};
                filter_names.push_back(std::move(*parsed));
            }
        }

        const bool wait_all = all_opt->value_or(false);
        const long timeout_ms =
            std::clamp<long>(timeout_opt->value_or(default_wait_timeout_ms), 100, max_wait_timeout_ms);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        std::unique_lock lock(mutex);
        const std::uint64_t start_seq = since_opt->value_or(next_seq);

        for (const std::string& wanted : filter_names) {
            if (findWorkerLocked(wanted) == nullptr) {
                return {.ok = false, .text = "Unknown worker '" + wanted + "'"};
            }
        }

        const auto matches_filter = [&](const Worker& w) {
            if (filter_names.empty()) return w.state != SwarmWorkerState::Killed;
            return std::ranges::any_of(filter_names, [&](const std::string& n) { return n == w.name; });
        };

        const auto is_done = [&] {
            if (stopping.load(std::memory_order_relaxed)) return true;
            std::size_t selected = 0;
            std::size_t working = 0;
            for (const std::shared_ptr<Worker>& w : workers) {
                if (!matches_filter(*w)) continue;
                ++selected;
                if (w->state == SwarmWorkerState::Working) ++working;
            }
            if (selected == 0) return true;
            if (wait_all) return working == 0;
            // Any-mode: wake as soon as any selected worker is not working OR a new board post arrived.
            return working < selected || next_seq > start_seq;
        };

        const bool completed = state_cv.wait_until(lock, deadline, is_done);
        std::string out = completed ? "" : "(wait timed out after " + std::to_string(timeout_ms) + "ms)\n";
        out += formatRosterAndBoardLocked(start_seq, 30);
        return {.ok = true, .text = std::move(out)};
    }

    ToolOutcome toolMerge(const std::string_view member, const std::string_view args_json) {
        if (member != "coordinator") {
            return {.ok = false, .text = "Only coordinator may call swarm_merge"};
        }
        auto name = json::requiredJsonString(args_json, "name");
        if (!name) return {.ok = false, .text = name.error()};
        auto strategy_opt = json::nullableJsonStringMember(args_json, "strategy");
        if (!strategy_opt) return {.ok = false, .text = strategy_opt.error()};
        auto msg_opt = json::nullableJsonStringMember(args_json, "commit_message");
        if (!msg_opt) return {.ok = false, .text = msg_opt.error()};
        auto auto_commit_opt = json::jsonBoolMember(args_json, "auto_commit_worker");
        if (!auto_commit_opt) return {.ok = false, .text = auto_commit_opt.error()};
        auto kill_after_opt = json::jsonBoolMember(args_json, "kill_after");
        if (!kill_after_opt) return {.ok = false, .text = kill_after_opt.error()};

        const std::string strategy =
            (*strategy_opt && !(*strategy_opt)->empty()) ? **strategy_opt : std::string("merge");
        if (strategy != "merge" && strategy != "ff" && strategy != "squash") {
            return {.ok = false, .text = "Invalid strategy '" + strategy + "' (expected merge, ff, or squash)"};
        }
        const bool auto_commit = auto_commit_opt->value_or(true);
        const bool kill_after = kill_after_opt->value_or(false);

        std::string branch;
        std::string worker_cwd;
        {
            const std::lock_guard lock(mutex);
            const std::shared_ptr<Worker> w = findWorkerLocked(*name);
            if (!w) return {.ok = false, .text = "Unknown worker '" + *name + "'"};
            if (w->state == SwarmWorkerState::Working) {
                return {.ok = false, .text = "Worker '" + *name + "' is still working; call swarm_wait first"};
            }
            if (w->workspace != "worktree" || w->branch.empty()) {
                return {.ok = false, .text = "Worker '" + *name + "' does not have a worktree branch to merge"};
            }
            branch = w->branch;
            worker_cwd = w->working_directory;
        }

        if (git_root.empty()) {
            return {.ok = false, .text = "Workspace is not a git repository"};
        }

        // Refuse to merge over dirty tracked changes in the main checkout.
        auto main_status = runGit(git_root, {"status", "--porcelain", "--untracked-files=no"});
        if (!main_status) return {.ok = false, .text = main_status.error()};
        if (main_status->exit_code != 0) return {.ok = false, .text = "git status failed: " + main_status->output};
        if (!main_status->output.empty()) {
            return {.ok = false,
                    .text = "Main checkout has uncommitted tracked changes; commit or stash them before swarm_merge"};
        }

        // Auto-commit any clean uncommitted edits left in the worker's worktree.
        std::error_code fs_ec;
        if (auto_commit && !worker_cwd.empty() && fs::is_directory(worker_cwd, fs_ec)) {
            auto wt_status = runGit(worker_cwd, {"status", "--porcelain"});
            if (wt_status && wt_status->exit_code == 0 && !wt_status->output.empty()) {
                auto added = runGit(worker_cwd, {"add", "-A"});
                if (!added || added->exit_code != 0) {
                    return {.ok = false, .text = "Failed staging worker worktree changes"};
                }
                const std::string wt_msg =
                    (*msg_opt && !(*msg_opt)->empty()) ? **msg_opt : ("swarm(" + *name + "): apply worker changes");
                auto committed = runGit(worker_cwd, {"commit", "-m", wt_msg});
                if (!committed || committed->exit_code != 0) {
                    committed = runGit(worker_cwd, {"-c", "user.name=MicroGravity", "-c",
                                                    "user.email=microgravity@local", "commit", "-m", wt_msg});
                }
                if (!committed || committed->exit_code != 0) {
                    return {.ok = false,
                            .text = "Failed committing worker worktree changes: " +
                                    (committed ? committed->output : committed.error())};
                }
            }
        }

        auto ahead = runGit(git_root, {"rev-list", "--count", "HEAD.." + branch});
        if (!ahead || ahead->exit_code != 0) {
            return {.ok = false, .text = "Failed inspecting worker branch '" + branch + "'"};
        }
        if (ahead->output == "0") {
            return {.ok = true, .text = "Worker '" + *name + "' (" + branch + ") has no new commits to merge"};
        }

        auto pre_head = runGit(git_root, {"rev-parse", "HEAD"});
        const std::string base_sha = (pre_head && pre_head->exit_code == 0) ? pre_head->output : std::string();
        const std::string commit_msg =
            (*msg_opt && !(*msg_opt)->empty()) ? **msg_opt : ("Merge swarm worker " + *name + " (" + branch + ")");

        std::expected<GitResult, std::string> merge_res;
        if (strategy == "ff") {
            merge_res = runGit(git_root, {"merge", "--ff-only", branch});
        } else if (strategy == "squash") {
            merge_res = runGit(git_root, {"merge", "--squash", branch});
            if (merge_res && merge_res->exit_code == 0) {
                auto committed = runGit(git_root, {"commit", "-m", commit_msg});
                if (!committed || committed->exit_code != 0) {
                    committed = runGit(git_root, {"-c", "user.name=MicroGravity", "-c", "user.email=microgravity@local",
                                                  "commit", "-m", commit_msg});
                }
                if (!committed || committed->exit_code != 0) {
                    const auto reverted = runGit(git_root, {"reset", "--merge"});
                    (void)reverted;
                    return {.ok = false,
                            .text = "Squash commit failed (reverted cleanly): " +
                                    (committed ? committed->output : committed.error())};
                }
            }
        } else {
            merge_res = runGit(git_root, {"merge", "--no-edit", "-m", commit_msg, branch});
            if (merge_res && merge_res->exit_code != 0 && merge_res->output.contains("Please tell me who you are")) {
                const auto aborted = runGit(git_root, {"merge", "--abort"});
                (void)aborted;
                merge_res = runGit(git_root, {"-c", "user.name=MicroGravity", "-c", "user.email=microgravity@local",
                                              "merge", "--no-edit", "-m", commit_msg, branch});
            }
        }

        if (!merge_res || merge_res->exit_code != 0) {
            if (strategy == "squash") {
                const auto reverted = runGit(git_root, {"reset", "--merge"});
                (void)reverted;
            } else {
                const auto aborted = runGit(git_root, {"merge", "--abort"});
                (void)aborted;
            }
            return {.ok = false,
                    .text = "Merge failed (main checkout left clean): " +
                            (merge_res ? merge_res->output : merge_res.error())};
        }

        auto post_head = runGit(git_root, {"rev-parse", "--short", "HEAD"});
        const std::string new_sha = (post_head && post_head->exit_code == 0) ? post_head->output : std::string("HEAD");
        std::string diffstat;
        if (!base_sha.empty()) {
            if (auto stat = runGit(git_root, {"diff", "--stat", base_sha + "..HEAD"}); stat && stat->exit_code == 0) {
                diffstat = stat->output;
            }
        }

        {
            const std::lock_guard lock(mutex);
            if (const std::shared_ptr<Worker> w = findWorkerLocked(*name)) {
                w->merged = true;
            }
            appendBoardLocked("coordinator", "@all",
                              "Merged worker '" + *name + "' (" + branch + ") via " + strategy + " -> " + new_sha);
        }
        notifyChange();

        std::string reply = "Merged '" + *name + "' (" + branch + ") via " + strategy + " at " + new_sha;
        if (!diffstat.empty()) reply += "\n" + diffstat;
        if (kill_after) {
            auto killed = killWorkerInternal(*name, true);
            if (killed) reply += "\n" + *killed;
        }
        return {.ok = true, .text = std::move(reply)};
    }

    std::expected<std::string, std::string> killWorkerInternal(const std::string_view name, const bool delete_branch) {
        if (name == "all") {
            std::vector<std::string> targets;
            {
                const std::lock_guard lock(mutex);
                for (const std::shared_ptr<Worker>& w : workers) {
                    if (w->state != SwarmWorkerState::Killed) targets.push_back(w->name);
                }
            }
            for (const std::string& t : targets) {
                const auto res = killWorkerInternal(t, delete_branch);
                (void)res;
            }
            return "Killed " + std::to_string(targets.size()) + " worker(s)";
        }

        std::shared_ptr<Worker> target;
        std::string wt_path;
        std::string branch;
        bool should_delete_branch = delete_branch;
        {
            const std::lock_guard lock(mutex);
            target = findWorkerLocked(name);
            if (!target) return std::unexpected("Unknown worker '" + std::string(name) + "'");
            if (target->state == SwarmWorkerState::Killed) {
                return "Worker '" + std::string(name) + "' is already killed";
            }
            target->state = SwarmWorkerState::Killed;
            target->current_tool.clear();
            if (target->workspace == "worktree") {
                wt_path = target->working_directory;
                branch = target->branch;
                if (target->merged) should_delete_branch = true;
            }
        }

        {
            const std::lock_guard qlock(target->queue_mutex);
            target->stop_requested = true;
            target->pending_prompts.clear();
        }
        target->queue_cv.notify_all();
        if (target->api) target->api->interrupt();
        if (target->thread.joinable()) target->thread.join();
        if (target->api) target->api->shutdown();

        if (!wt_path.empty() && !git_root.empty()) {
            const auto removed = runGit(git_root, {"worktree", "remove", "--force", wt_path});
            (void)removed;
            std::error_code ec;
            fs::remove_all(wt_path, ec);
            if (should_delete_branch && !branch.empty()) {
                const auto del = runGit(git_root, {"branch", "-D", branch});
                (void)del;
            }
        }
        notifyChange();
        return "Killed worker '" + std::string(name) + "'";
    }

    ToolOutcome toolKill(const std::string_view member, const std::string_view args_json) {
        if (member != "coordinator") {
            return {.ok = false, .text = "Only coordinator may call swarm_kill"};
        }
        auto name = json::requiredJsonString(args_json, "name");
        if (!name) return {.ok = false, .text = name.error()};
        auto del_opt = json::jsonBoolMember(args_json, "delete_branch");
        if (!del_opt) return {.ok = false, .text = del_opt.error()};
        auto res = killWorkerInternal(*name, del_opt->value_or(false));
        if (!res) return {.ok = false, .text = res.error()};
        return {.ok = true, .text = std::move(*res)};
    }

    ToolOutcome dispatchTool(const std::string_view member, const std::string_view tool_name,
                             const std::string_view args_json) {
        if (tool_name == "swarm_spawn") return toolSpawn(member, args_json);
        if (tool_name == "swarm_post") return toolPost(member, args_json);
        if (tool_name == "swarm_read") return toolRead(args_json);
        if (tool_name == "swarm_wait") return toolWait(member, args_json);
        if (tool_name == "swarm_merge") return toolMerge(member, args_json);
        if (tool_name == "swarm_kill") return toolKill(member, args_json);
        return {.ok = false, .text = "Unknown swarm tool: " + std::string(tool_name)};
    }

    void handleClientConnection(const int client_fd) {
        auto line = readLineFd(client_fd, &stopping);
        if (!line) {
            ::close(client_fd);
            return;
        }
        auto member = json::nullableJsonStringMember(*line, "member");
        auto tool = json::nullableJsonStringMember(*line, "tool");
        auto args = json::findJsonMember(*line, "arguments");
        ToolOutcome outcome;
        if (!member || !*member || !tool || !*tool) {
            outcome = {.ok = false, .text = "Malformed swarm IPC request"};
        } else {
            const std::string_view args_view = (args && *args && **args != "null") ? **args : "{}";
            outcome = dispatchTool(**member, **tool, args_view);
        }

        std::string response = outcome.ok ? R"({"ok":true,"text":)" : R"({"ok":false,"text":)";
        json::appendJsonString(response, outcome.text);
        response += "}\n";
        const auto written = writeAllFd(client_fd, response);
        (void)written;
        ::close(client_fd);
    }

    void pruneFinishedClientsLocked() {
        std::erase_if(client_threads, [](std::unique_ptr<ClientTask>& task) {
            if (!task->done.load(std::memory_order_acquire)) return false;
            if (task->thread.joinable()) task->thread.join();
            return true;
        });
    }

    void acceptLoop() {
        while (!stopping.load(std::memory_order_relaxed)) {
            pollfd pfd{.fd = listen_fd, .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, 50);
            if (ready <= 0) continue;
            const int client_fd = ::accept(listen_fd, nullptr, nullptr);
            if (client_fd < 0) continue;

            const std::lock_guard lock(client_threads_mutex);
            pruneFinishedClientsLocked();
            auto task = std::make_unique<ClientTask>();
            ClientTask* raw = task.get();
            raw->thread = std::thread([this, client_fd, raw] {
                handleClientConnection(client_fd);
                raw->done.store(true, std::memory_order_release);
            });
            client_threads.push_back(std::move(task));
        }
    }

    void shutdownAll() {
        if (stopping.exchange(true)) return;
        state_cv.notify_all();

        if (accept_thread.joinable()) accept_thread.join();

        // Interrupt and join all workers first so pending swarm_wait/worker turns exit promptly.
        const auto killed = killWorkerInternal("all", false);
        (void)killed;

        {
            std::vector<std::unique_ptr<ClientTask>> to_join;
            {
                const std::lock_guard lock(client_threads_mutex);
                to_join.swap(client_threads);
            }
            for (const std::unique_ptr<ClientTask>& task : to_join) {
                if (task->thread.joinable()) task->thread.join();
            }
        }

        if (listen_fd >= 0) {
            ::close(listen_fd);
            listen_fd = -1;
        }
        if (!socket_path.empty()) {
            std::error_code ec;
            fs::remove(socket_path, ec);
        }
    }

    ~Impl() { shutdownAll(); }
};

SwarmManager::SwarmManager(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SwarmManager::~SwarmManager() = default;

std::expected<std::unique_ptr<SwarmManager>, std::string> SwarmManager::start(SwarmOptions options) {
    auto impl = std::make_unique<Impl>();
    impl->options = std::move(options);
    impl->swarm_id = makeShortId();

    std::error_code ec;
    if (impl->options.base_config.working_directory.empty()) {
        const fs::path cwd = fs::current_path(ec);
        impl->primary_cwd = ec ? std::string(".") : cwd.string();
    } else {
        const fs::path canon = fs::weakly_canonical(impl->options.base_config.working_directory, ec);
        impl->primary_cwd = ec ? impl->options.base_config.working_directory : canon.string();
    }

    if (auto top = runGit(impl->primary_cwd, {"rev-parse", "--show-toplevel"}); top && top->exit_code == 0) {
        impl->git_root = top->output;
    }

    if (auto home = homeDirectory()) {
        impl->swarm_dir = *home / "swarms" / impl->swarm_id;
    } else {
        impl->swarm_dir = fs::temp_directory_path(ec) / ("microgravity-swarm-" + impl->swarm_id);
    }
    fs::create_directories(impl->swarm_dir, ec);
    if (ec) {
        return std::unexpected("Could not create swarm directory: " + ec.message());
    }
    impl->board_path = impl->swarm_dir / "board.jsonl";

    sockaddr_un addr{};
    std::string sock = (impl->swarm_dir / "swarm.sock").string();
    if (sock.size() >= sizeof(addr.sun_path) - 4) {
        sock = "/tmp/mg-swarm-" + impl->swarm_id + ".sock";
    }
    impl->socket_path = sock;
    fs::remove(impl->socket_path, ec);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return std::unexpected("Could not create AF_UNIX swarm socket: " + std::generic_category().message(errno));
    }
    addr.sun_family = AF_UNIX;
    if (!copySunPath(addr, impl->socket_path)) {
        ::close(fd);
        return std::unexpected("Swarm socket path is too long: " + impl->socket_path);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX bind() requires sockaddr*.
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int saved_errno = errno;
        ::close(fd);
        return std::unexpected("Could not bind swarm socket '" + impl->socket_path +
                               "': " + std::generic_category().message(saved_errno));
    }
    (void)::chmod(impl->socket_path.c_str(), 0600);
    if (::listen(fd, 16) != 0) {
        const int saved_errno = errno;
        ::close(fd);
        fs::remove(impl->socket_path, ec);
        return std::unexpected("Could not listen on swarm socket: " + std::generic_category().message(saved_errno));
    }

    impl->listen_fd = fd;
    impl->accept_thread = std::thread([raw = impl.get()] { raw->acceptLoop(); });
    return std::unique_ptr<SwarmManager>(new SwarmManager(std::move(impl)));
}

McpStdioServerConfig SwarmManager::mcpServerConfigFor(const std::string_view member) const {
    return impl_->mcpConfigFor(member);
}

std::string SwarmManager::coordinatorInstructions() const {
    return "Swarm mode is active (swarm " + impl_->swarm_id +
           "). You are '@coordinator'. You have `swarm_spawn`, `swarm_post`, `swarm_read`, `swarm_wait`, "
           "`swarm_merge`, and `swarm_kill` (server `swarm`). "
           "For tasks that split cleanly into independent workstreams, spawn named workers via `swarm_spawn` "
           "(use `workspace: \"worktree\"` for parallel editors so each works on its own git branch, and "
           "`workspace: \"inherit\"` for read-only researchers/reviewers). Workers auto-approve tool calls and "
           "have Code Mode enabled. Use `swarm_wait` to wait for workers without polling, `swarm_read` to inspect "
           "the board/roster, `swarm_post` to wake or steer waiting workers, `swarm_merge` to land a finished "
           "worktree branch back into the main checkout cleanly, and `swarm_kill` when a worker is done.";
}

std::string SwarmManager::id() const { return impl_->swarm_id; }

std::string SwarmManager::socketPath() const { return impl_->socket_path; }

SwarmSnapshot SwarmManager::snapshot() const {
    const std::lock_guard lock(impl_->mutex);
    SwarmSnapshot snap;
    snap.id = impl_->swarm_id;
    snap.board_path = impl_->board_path.string();
    snap.board = impl_->board;
    snap.workers.reserve(impl_->workers.size());
    for (const std::shared_ptr<Impl::Worker>& w : impl_->workers) {
        snap.workers.push_back({
            .name = w->name,
            .model = w->model,
            .effort = w->effort,
            .workspace = w->workspace,
            .working_directory = w->working_directory,
            .branch = w->branch,
            .current_tool = w->current_tool,
            .last_summary = w->last_summary,
            .state = w->state,
            .merged = w->merged,
        });
    }
    return snap;
}

std::expected<std::string, std::string> SwarmManager::postMessage(const std::string_view from,
                                                                  const std::string_view to,
                                                                  const std::string_view text) {
    std::string args = R"({"to":)";
    json::appendJsonString(args, to);
    args += R"(,"message":)";
    json::appendJsonString(args, text);
    args += '}';
    const ToolOutcome outcome = impl_->toolPost(from, args);
    if (!outcome.ok) return std::unexpected(outcome.text);
    return outcome.text;
}

std::expected<std::string, std::string> SwarmManager::killWorker(const std::string_view name,
                                                                 const bool delete_branch) {
    return impl_->killWorkerInternal(name, delete_branch);
}

void SwarmManager::shutdown() { impl_->shutdownAll(); }

namespace {

constexpr std::string_view coordinatorSwarmToolsJson() {
    return R"({"tools":[)"
           R"({"name":"swarm_spawn","description":"Spawn a named swarm worker running asynchronously with auto-approved tools and Code Mode. Posts the brief on the shared board.","inputSchema":{"type":"object","required":["name","brief"],"properties":{"name":{"type":"string","description":"Short lowercase worker name (a-z, 0-9, -, _)."},"brief":{"type":"string","description":"Clear assignment: what the worker owns and what done looks like."},"model":{"type":"string","description":"Optional Antigravity model override for this worker."},"effort":{"type":"string","description":"Optional thinking effort override for this worker."},"workspace":{"type":"string","enum":["inherit","worktree"],"description":"inherit shares the repo root (readers/reviewers); worktree creates an isolated git worktree branch (parallel editors). Default inherit."}}}})"
           R"(,{"name":"swarm_post","description":"Post a message to the shared swarm board. Mentioning @<worker> or @all wakes waiting workers automatically.","inputSchema":{"type":"object","required":["to","message"],"properties":{"to":{"type":"string","description":"Recipient: @<worker>, @all, or @coordinator."},"message":{"type":"string","description":"Message text to post on the board."}}}})"
           R"(,{"name":"swarm_read","description":"Read the live worker roster (state, model, branch, current tool) and recent board messages.","inputSchema":{"type":"object","properties":{"since":{"type":"integer","description":"Return board messages with seq > since. Default 0."},"limit":{"type":"integer","description":"Max board messages to return (default 30, max 100)."}}}})"
           R"(,{"name":"swarm_wait","description":"Block until any (or all) active workers finish their turn or post to the board.","inputSchema":{"type":"object","properties":{"names":{"type":"array","items":{"type":"string"},"description":"Optional list of worker names to wait for; omit for all active workers."},"all":{"type":"boolean","description":"Wait until every targeted worker is no longer working. Default false."},"since":{"type":"integer","description":"Board sequence cursor to detect new messages."},"timeout_ms":{"type":"integer","description":"Max wait in milliseconds (default 60000, max 300000)."}}}})"
           R"(,{"name":"swarm_merge","description":"Merge a finished worktree worker's branch cleanly back into the main checkout (auto-aborting on conflict so main stays clean).","inputSchema":{"type":"object","required":["name"],"properties":{"name":{"type":"string","description":"Worker name whose worktree branch to land."},"strategy":{"type":"string","enum":["merge","ff","squash"],"description":"Merge strategy: merge (default), ff, or squash."},"commit_message":{"type":"string","description":"Optional commit message for merge/squash/auto-commit."},"auto_commit_worker":{"type":"boolean","description":"Stage and commit uncommitted edits in the worker worktree before merging. Default true."},"kill_after":{"type":"boolean","description":"Kill the worker and delete its worktree/branch after a clean merge. Default false."}}}})"
           R"(,{"name":"swarm_kill","description":"Permanently stop a worker (or 'all') and remove its temporary git worktree.","inputSchema":{"type":"object","required":["name"],"properties":{"name":{"type":"string","description":"Worker name, or 'all' to stop every worker."},"delete_branch":{"type":"boolean","description":"Also delete the worker's git branch (always true if already merged). Default false."}}}})"
           R"(]})";
}

constexpr std::string_view workerSwarmToolsJson() {
    return R"({"tools":[)"
           R"({"name":"swarm_post","description":"Post a status update, handoff, or question to the shared swarm board (use to='@coordinator' or '@all').","inputSchema":{"type":"object","required":["to","message"],"properties":{"to":{"type":"string","description":"Recipient: @coordinator, @all, or @<peer>."},"message":{"type":"string","description":"Message text to post on the board."}}}})"
           R"(,{"name":"swarm_read","description":"Read the live swarm roster and recent board messages.","inputSchema":{"type":"object","properties":{"since":{"type":"integer","description":"Return board messages with seq > since. Default 0."},"limit":{"type":"integer","description":"Max board messages to return (default 30, max 100)."}}}})"
           R"(]})";
}

void writeMcpResult(std::ostream& output, const std::string_view raw_id, const std::string_view result_json) {
    output << R"({"jsonrpc":"2.0","id":)" << raw_id << R"(,"result":)" << result_json << "}\n" << std::flush;
}

void writeMcpError(std::ostream& output, const std::string_view raw_id, const int code, const std::string_view msg) {
    std::string line = R"({"jsonrpc":"2.0","id":)";
    line += raw_id.empty() ? "null" : raw_id;
    line += R"(,"error":{"code":)" + std::to_string(code) + R"(,"message":)";
    json::appendJsonString(line, msg);
    line += "}}\n";
    output << line << std::flush;
}

ToolOutcome callSwarmSocket(const std::string_view socket_path, const std::string_view member,
                            const std::string_view tool_name, const std::string_view args_json) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return {.ok = false, .text = "Could not create socket: " + std::generic_category().message(errno)};
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (!copySunPath(addr, socket_path)) {
        ::close(fd);
        return {.ok = false, .text = "Swarm socket path is too long"};
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX connect() requires sockaddr*.
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int saved_errno = errno;
        ::close(fd);
        return {.ok = false,
                .text = "Could not connect to swarm coordinator: " + std::generic_category().message(saved_errno)};
    }

    std::string req = R"({"member":)";
    json::appendJsonString(req, member);
    req += R"(,"tool":)";
    json::appendJsonString(req, tool_name);
    req += R"(,"arguments":)";
    req += args_json.empty() ? "{}" : args_json;
    req += "}\n";

    if (auto sent = writeAllFd(fd, req); !sent) {
        ::close(fd);
        return {.ok = false, .text = sent.error()};
    }
    auto resp = readLineFd(fd);
    ::close(fd);
    if (!resp) return {.ok = false, .text = resp.error()};

    auto ok_opt = json::jsonBoolMember(*resp, "ok");
    auto text_opt = json::nullableJsonStringMember(*resp, "text");
    if (!ok_opt || !text_opt) {
        return {.ok = false, .text = "Invalid response from swarm coordinator"};
    }
    return {
        .ok = ok_opt->value_or(false),
        .text = (*text_opt) ? std::move(**text_opt) : std::string(),
    };
}

}  // namespace

int runSwarmMcpBridge(const std::string_view socket_path, const std::string_view member, std::istream& input,
                      std::ostream& output) {
    (void)::signal(SIGPIPE, SIG_IGN);
    const bool is_coordinator = (member == "coordinator");

    for (std::string line; std::getline(input, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;

        auto id_member = json::findJsonMember(line, "id");
        if (!id_member) {
            writeMcpError(output, "null", -32700, "Parse error: " + id_member.error());
            continue;
        }
        const bool has_id = id_member->has_value() && **id_member != "null";
        const std::string_view raw_id = has_id ? **id_member : std::string_view();

        auto method = json::nullableJsonStringMember(line, "method");
        if (!method) {
            if (has_id) writeMcpError(output, raw_id, -32600, "Invalid Request: " + method.error());
            continue;
        }
        if (!*method) {
            if (has_id) writeMcpError(output, raw_id, -32600, "Invalid Request: missing method");
            continue;
        }
        if (!has_id) continue;

        const std::string_view method_name = **method;
        auto params_member = json::findJsonMember(line, "params");
        const std::string_view params =
            (params_member && *params_member && **params_member != "null") ? **params_member : "{}";

        if (method_name == "initialize") {
            std::string version(mcp_default_protocol_version);
            if (auto req_ver = json::nullableJsonStringMember(params, "protocolVersion");
                req_ver && *req_ver && !(*req_ver)->empty()) {
                version = std::move(**req_ver);
            }
            std::string res = R"({"protocolVersion":)";
            json::appendJsonString(res, version);
            res += R"(,"capabilities":{"tools":{}},"serverInfo":{"name":"microgravity-swarm","version":)";
            json::appendJsonString(res, server_version);
            res += "}}";
            writeMcpResult(output, raw_id, res);
            continue;
        }
        if (method_name == "ping") {
            writeMcpResult(output, raw_id, "{}");
            continue;
        }
        if (method_name == "tools/list") {
            writeMcpResult(output, raw_id, is_coordinator ? coordinatorSwarmToolsJson() : workerSwarmToolsJson());
            continue;
        }
        if (method_name == "tools/call") {
            auto tool_name = json::nullableJsonStringMember(params, "name");
            if (!tool_name || !*tool_name) {
                writeMcpError(output, raw_id, -32602, "Invalid params: missing tool name");
                continue;
            }
            auto args_member = json::findJsonMember(params, "arguments");
            if (!args_member) {
                writeMcpError(output, raw_id, -32602, "Invalid params: " + args_member.error());
                continue;
            }
            const std::string_view args_json = (*args_member && **args_member != "null") ? **args_member : "{}";
            const ToolOutcome outcome = callSwarmSocket(socket_path, member, **tool_name, args_json);
            std::string res = R"({"content":[{"type":"text","text":)";
            json::appendJsonString(res, outcome.text);
            res += outcome.ok ? R"(}],"isError":false})" : R"(}],"isError":true})";
            writeMcpResult(output, raw_id, res);
            continue;
        }
        writeMcpError(output, raw_id, -32601, "Method not found: " + std::string(method_name));
    }
    return 0;
}

}  // namespace microgravity
