// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "codemode.h"

#include <regex.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares sigprocmask/kill here.
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <istream>
#include <limits>
#include <optional>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "edit.h"
#include "json.h"

namespace microgravity {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_ops_hard_cap = 128;
constexpr std::size_t max_glob_matches = 1000;
constexpr std::size_t max_grep_matches_cap = 200;
constexpr std::size_t default_grep_matches = 50;
constexpr std::size_t max_grep_line_chars = 300;
constexpr std::size_t max_shell_output_bytes = std::size_t{16} * 1024;
constexpr std::size_t max_read_output_bytes = std::size_t{32} * 1024;
constexpr std::size_t max_recursive_rm_entries = 256;
constexpr std::size_t max_brace_expansions = 32;
constexpr long min_timeout_ms = 100;
constexpr long max_timeout_ms = 300000;
constexpr std::string_view mcp_default_protocol_version = "2025-03-26";
constexpr std::string_view server_version = "0.1.0";

using StringPairs = std::vector<std::pair<std::string, std::string>>;
using FileListMap = std::vector<std::pair<std::string, std::vector<std::string>>>;

std::string toLowerAscii(const std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string compactSingleLine(const std::string_view text, const std::size_t max_len) {
    std::string out;
    out.reserve(std::min(text.size(), max_len + 4));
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
        if (out.size() >= max_len) {
            out.resize(max_len);
            out += "...";
            break;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::size_t countLines(const std::string_view text) {
    if (text.empty()) return 0;
    std::size_t lines = static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
    if (text.back() != '\n') ++lines;
    return lines;
}

std::pair<std::size_t, std::size_t> countDiffLines(const std::string_view old_text, const std::string_view new_text) {
    const EditResult diff = diffEditResult({}, old_text, new_text);
    std::size_t added = 0;
    std::size_t removed = 0;
    for (const EditHunk& hunk : diff.hunks) {
        added += hunk.added_lines.size();
        removed += hunk.removed_lines.size();
    }
    return {added, removed};
}

bool containsNul(const std::string_view text) noexcept { return text.contains('\0'); }

bool isSkippedDir(const std::string_view name) noexcept {
    return name == ".git" || name == "node_modules" || name == ".hg" || name == ".svn";
}

void sortStringsByLength(std::vector<std::string>& items, const bool descending) {
    for (std::size_t i = 1; i < items.size(); ++i) {
        std::string key = std::move(items[i]);
        std::size_t j = i;
        while (j > 0 && (descending ? (items[j - 1].size() < key.size()) : (items[j - 1].size() > key.size()))) {
            items[j] = std::move(items[j - 1]);
            --j;
        }
        items[j] = std::move(key);
    }
}

void sortAndUniqueStrings(std::vector<std::string>& items) {
    for (std::size_t i = 1; i < items.size(); ++i) {
        std::string key = std::move(items[i]);
        std::size_t j = i;
        while (j > 0 && items[j - 1] > key) {
            items[j] = std::move(items[j - 1]);
            --j;
        }
        items[j] = std::move(key);
    }
    items.erase(std::ranges::unique(items).begin(), items.end());
}

std::string stripTrailingSlash(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

bool isWithinRootString(const std::string_view candidate, const std::string_view root) noexcept {
    if (root == "/") return !candidate.empty() && candidate.front() == '/';
    if (candidate.size() < root.size()) return false;
    if (!candidate.starts_with(root)) return false;
    return candidate.size() == root.size() || candidate[root.size()] == '/';
}

std::string relativeToBase(const std::string_view path, const std::string_view base) {
    if (base == "/") return path.size() > 1 ? std::string(path.substr(1)) : std::string();
    if (path.size() > base.size() && path.starts_with(base) && path[base.size()] == '/') {
        return std::string(path.substr(base.size() + 1));
    }
    if (path == base) return ".";
    return std::string(path);
}

std::string_view baseName(const std::string_view path) noexcept {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string parentDir(const std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) return {};
    return slash == 0 ? std::string("/") : std::string(path.substr(0, slash));
}

class WorkspaceRoots {
public:
    explicit WorkspaceRoots(const CodeModeOptions& options) {
        std::error_code ec;
        fs::path base = options.root;
        if (base.empty()) {
            base = fs::current_path(ec);
            if (ec) base = ".";
        }
        const fs::path canonical_base = fs::weakly_canonical(base, ec);
        primary_ =
            stripTrailingSlash((ec ? base.lexically_normal() : canonical_base.lexically_normal()).generic_string());
        roots_.push_back(primary_);

        for (const fs::path& extra : options.additional_roots) {
            if (extra.empty()) continue;
            ec.clear();
            const fs::path resolved = fs::weakly_canonical(extra, ec);
            if (!ec) {
                roots_.push_back(stripTrailingSlash(resolved.lexically_normal().generic_string()));
            }
        }
    }

    [[nodiscard]] const std::string& primary() const noexcept { return primary_; }

    [[nodiscard]] bool contains(const std::string_view canonical_path) const noexcept {
        return std::ranges::any_of(
            roots_, [canonical_path](const std::string& root) { return isWithinRootString(canonical_path, root); });
    }

    [[nodiscard]] std::expected<std::string, std::string> resolve(const std::string_view raw,
                                                                  const bool parent_only = false) const {
        if (raw.empty() || containsNul(raw)) {
            return std::unexpected("Invalid path");
        }
        const fs::path input(raw);
        const fs::path joined = input.is_absolute() ? input : (fs::path(primary_) / input);

        std::error_code ec;
        if (parent_only) {
            const std::string name = joined.filename().generic_string();
            if (name.empty() || name == "." || name == "..") {
                return std::unexpected("Refusing to remove directory entry '" + std::string(raw) + "'");
            }
            const fs::path parent_raw = joined.parent_path();
            const fs::path parent_canon =
                fs::weakly_canonical(parent_raw.empty() ? fs::path(primary_) : parent_raw, ec).lexically_normal();
            const std::string parent = stripTrailingSlash(parent_canon.generic_string());
            if (ec || !contains(parent)) {
                return std::unexpected("Path escapes workspace: " + std::string(raw));
            }
            std::string resolved = (parent == "/" ? std::string("/") : parent + "/") + name;
            if (!contains(resolved) || resolved == primary_) {
                return std::unexpected("Path escapes workspace: " + std::string(raw));
            }
            return resolved;
        }

        const fs::path canon = fs::weakly_canonical(joined, ec).lexically_normal();
        if (ec) {
            return std::unexpected("Could not resolve path '" + std::string(raw) + "': " + ec.message());
        }
        std::string resolved = stripTrailingSlash(canon.generic_string());
        if (!contains(resolved)) {
            return std::unexpected("Path escapes workspace: " + std::string(raw));
        }
        return resolved;
    }

    [[nodiscard]] std::string display(const std::string_view absolute) const {
        return isWithinRootString(absolute, primary_) ? relativeToBase(absolute, primary_) : std::string(absolute);
    }

private:
    std::string primary_;
    std::vector<std::string> roots_;
};

std::vector<std::string> expandGlobBraces(const std::string_view pattern) {
    std::vector<std::string> results{std::string(pattern)};
    bool changed = true;
    while (changed && results.size() < max_brace_expansions) {
        changed = false;
        std::vector<std::string> next;
        for (const std::string& current : results) {
            const std::size_t open = current.find('{');
            if (open == std::string::npos) {
                next.push_back(current);
                continue;
            }
            std::size_t depth = 0;
            std::size_t close = std::string::npos;
            std::vector<std::size_t> commas;
            for (std::size_t idx = open; idx < current.size(); ++idx) {
                if (current[idx] == '{') {
                    ++depth;
                } else if (current[idx] == '}') {
                    --depth;
                    if (depth == 0) {
                        close = idx;
                        break;
                    }
                } else if (current[idx] == ',' && depth == 1) {
                    commas.push_back(idx);
                }
            }
            if (close == std::string::npos || commas.empty()) {
                next.push_back(current);
                continue;
            }
            changed = true;
            const std::string_view view(current);
            const std::string_view prefix = view.substr(0, open);
            const std::string_view suffix = view.substr(close + 1);
            std::size_t seg_start = open + 1;
            commas.push_back(close);
            for (const std::size_t sep : commas) {
                if (next.size() >= max_brace_expansions) break;
                std::string expanded;
                expanded.reserve(prefix.size() + (sep - seg_start) + suffix.size());
                expanded.append(prefix);
                expanded.append(view.substr(seg_start, sep - seg_start));
                expanded.append(suffix);
                next.push_back(std::move(expanded));
                seg_start = sep + 1;
            }
        }
        results = std::move(next);
    }
    return results;
}

bool matchGlobAtom(const std::string_view pat, const std::string_view str, std::size_t p, std::size_t s,
                   std::size_t& steps) {
    if (++steps > 100000) return false;
    while (p < pat.size()) {
        if (pat[p] == '*') {
            if (p + 1 < pat.size() && pat[p + 1] == '*') {
                p += 2;
                const bool slash_after = (p < pat.size() && pat[p] == '/');
                if (slash_after) ++p;
                if (p == pat.size()) return true;
                if (matchGlobAtom(pat, str, p, s, steps)) return true;
                for (std::size_t idx = s; idx < str.size(); ++idx) {
                    if ((!slash_after || str[idx] == '/') && matchGlobAtom(pat, str, p, idx + 1, steps)) {
                        return true;
                    }
                }
                return false;
            }
            ++p;
            while (p < pat.size() && pat[p] == '*' && (p + 1 >= pat.size() || pat[p + 1] != '*')) ++p;
            for (std::size_t idx = s;; ++idx) {
                if (matchGlobAtom(pat, str, p, idx, steps)) return true;
                if (idx == str.size() || str[idx] == '/') return false;
            }
        }
        if (s == str.size()) return false;
        if (pat[p] == '?') {
            if (str[s] == '/') return false;
            ++p;
            ++s;
            continue;
        }
        if (pat[p] == '[') {
            if (str[s] == '/') return false;
            std::size_t end = p + 1;
            bool negate = false;
            if (end < pat.size() && (pat[end] == '!' || pat[end] == '^')) {
                negate = true;
                ++end;
            }
            if (end < pat.size() && pat[end] == ']') ++end;
            while (end < pat.size() && pat[end] != ']') ++end;
            if (end == pat.size()) {
                if (str[s] != '[') return false;
                ++p;
                ++s;
                continue;
            }
            bool matched = false;
            const auto target = static_cast<unsigned char>(str[s]);
            for (std::size_t idx = p + 1 + (negate ? 1U : 0U); idx < end; ++idx) {
                if (idx + 2 < end && pat[idx + 1] == '-') {
                    if (target >= static_cast<unsigned char>(pat[idx]) &&
                        target <= static_cast<unsigned char>(pat[idx + 2])) {
                        matched = true;
                    }
                    idx += 2;
                } else if (static_cast<unsigned char>(pat[idx]) == target) {
                    matched = true;
                }
            }
            if (matched == negate) return false;
            p = end + 1;
            ++s;
            continue;
        }
        if (pat[p] != str[s]) return false;
        ++p;
        ++s;
    }
    return s == str.size();
}

bool matchGlob(const std::vector<std::string>& patterns, const std::string_view rel_path) {
    for (const std::string& pattern : patterns) {
        std::size_t steps = 0;
        if (matchGlobAtom(pattern, rel_path, 0, 0, steps)) return true;
    }
    return false;
}

std::expected<std::string, std::string> readDiskFile(const std::string& path, const std::size_t max_bytes,
                                                     const bool reject_binary) {
    std::error_code ec;
    const auto st = fs::status(path, ec);
    if (ec || !fs::exists(st)) return std::unexpected("File not found");
    if (!fs::is_regular_file(st)) return std::unexpected("Not a regular file");
    const auto size = fs::file_size(path, ec);
    if (ec) return std::unexpected("Could not stat file: " + ec.message());
    if (size > max_bytes) {
        return std::unexpected("File exceeds size limit (" + std::to_string(size) + " bytes)");
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::unexpected("Could not open file for reading");
    std::string content(static_cast<std::size_t>(size), '\0');
    if (size > 0) {
        file.read(content.data(), static_cast<std::streamsize>(size));
        if (!file && !file.eof()) return std::unexpected("Failed reading file");
        content.resize(static_cast<std::size_t>(file.gcount()));
    }
    if (reject_binary && containsNul(content)) {
        return std::unexpected("Refusing to process binary file");
    }
    return content;
}

std::expected<void, std::string> writeFileAtomic(const std::string& path, const std::string_view content,
                                                 const std::optional<fs::perms> perms, std::uint64_t& temp_seq) {
    const std::string parent = parentDir(path);
    const std::string tmp = (parent == "/" ? std::string("/") : parent + "/") + ".microgravity-tmp-" +
                            std::to_string(::getpid()) + "-" + std::to_string(++temp_seq);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return std::unexpected("Could not create temp file");
        if (!content.empty()) {
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            if (!out) {
                std::error_code rm_ec;
                fs::remove(tmp, rm_ec);
                return std::unexpected("Failed writing temp file");
            }
        }
        out.flush();
        if (!out) {
            std::error_code rm_ec;
            fs::remove(tmp, rm_ec);
            return std::unexpected("Failed flushing temp file");
        }
    }
    std::error_code ec;
    if (perms) {
        fs::permissions(tmp, *perms, fs::perm_options::replace, ec);
        ec.clear();
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        return std::unexpected("Failed committing file: " + ec.message());
    }
    return {};
}

// Flat virtual overlay supporting atomic staging, commit before shell, and rollback.
class StagingLayer {
public:
    struct StagedEntry {
        std::string path;
        bool exists = false;
        bool dirty = false;
        bool flushed = false;
        bool originally_existed = false;
        bool original_is_symlink = false;
        std::string original_symlink_target;
        fs::perms original_perms = fs::perms::none;
        std::string original_content;
        std::string content;
    };

    struct RollbackStats {
        std::size_t staged_discarded = 0;
        std::size_t flushed_restored = 0;
    };

    StagingLayer(const WorkspaceRoots& roots, const CodeModeOptions& options) : roots_(roots), options_(options) {}

    [[nodiscard]] const std::vector<StagedEntry>& entries() const noexcept { return entries_; }

    [[nodiscard]] const StagedEntry* find(const std::string_view path) const noexcept {
        for (const StagedEntry& entry : entries_) {
            if (entry.path == path) return &entry;
        }
        return nullptr;
    }

    StagedEntry* findMut(const std::string_view path) noexcept {
        for (StagedEntry& entry : entries_) {
            if (entry.path == path) return &entry;
        }
        return nullptr;
    }

    [[nodiscard]] bool virtuallyExists(const std::string& path) const {
        if (const StagedEntry* found = find(path); found != nullptr) {
            return found->exists;
        }
        std::error_code ec;
        return fs::exists(fs::symlink_status(path, ec));
    }

    [[nodiscard]] std::expected<std::string, std::string> readText(const std::string& path) const {
        if (const StagedEntry* found = find(path); found != nullptr) {
            if (!found->exists) return std::unexpected("File not found: " + roots_.display(path));
            if (containsNul(found->content)) {
                return std::unexpected("Refusing to process binary file: " + roots_.display(path));
            }
            return found->content;
        }
        auto loaded = readDiskFile(path, options_.max_file_bytes, true);
        if (!loaded) return std::unexpected(roots_.display(path) + ": " + loaded.error());
        return loaded;
    }

    std::expected<StagedEntry*, std::string> ensureLoaded(const std::string& path, const bool allow_missing,
                                                          const bool reject_binary) {
        if (StagedEntry* found = findMut(path); found != nullptr) {
            if (!allow_missing && !found->exists) return std::unexpected("File not found: " + roots_.display(path));
            if (reject_binary && found->exists && containsNul(found->content)) {
                return std::unexpected("Refusing to edit binary file: " + roots_.display(path));
            }
            return found;
        }

        std::error_code ec;
        const auto lstat = fs::symlink_status(path, ec);
        StagedEntry entry;
        entry.path = path;
        if (fs::exists(lstat)) {
            if (fs::is_symlink(lstat)) {
                entry.originally_existed = true;
                entry.original_is_symlink = true;
                entry.original_symlink_target = fs::read_symlink(path, ec).generic_string();
                if (ec) return std::unexpected("Could not read symlink: " + roots_.display(path));
                entry.exists = true;
            } else if (fs::is_regular_file(lstat)) {
                auto content = readDiskFile(path, options_.max_file_bytes, reject_binary);
                if (!content) return std::unexpected(roots_.display(path) + ": " + content.error());
                if (staged_bytes_ + backup_bytes_ + (content->size() * 2) > options_.max_staged_bytes) {
                    return std::unexpected("Staged memory budget exceeded");
                }
                entry.originally_existed = true;
                entry.original_perms = lstat.permissions();
                entry.original_content = *content;
                entry.content = std::move(*content);
                entry.exists = true;
                backup_bytes_ += entry.original_content.size();
                staged_bytes_ += entry.content.size();
            } else {
                return std::unexpected("Not a regular file: " + roots_.display(path));
            }
        } else if (!allow_missing) {
            return std::unexpected("File not found: " + roots_.display(path));
        }

        entries_.push_back(std::move(entry));
        return &entries_.back();
    }

    std::expected<void, std::string> stageWrite(const std::string& path, std::string new_content) {
        if (new_content.size() > options_.max_file_bytes) {
            return std::unexpected("Content exceeds max file size for " + roots_.display(path));
        }
        auto entry = ensureLoaded(path, true, false);
        if (!entry) return std::unexpected(entry.error());
        if ((*entry)->original_is_symlink) {
            return std::unexpected("Refusing to overwrite symlink directly: " + roots_.display(path));
        }
        const std::size_t old_size = (*entry)->content.size();
        if (new_content.size() > old_size &&
            staged_bytes_ + backup_bytes_ + (new_content.size() - old_size) > options_.max_staged_bytes) {
            return std::unexpected("Staged memory budget exceeded");
        }
        staged_bytes_ = staged_bytes_ - old_size + new_content.size();
        (*entry)->content = std::move(new_content);
        (*entry)->exists = true;
        (*entry)->dirty = true;
        return {};
    }

    std::expected<std::size_t, std::string> stageRemove(const std::string& path, const bool recursive,
                                                        const bool ignore_missing) {
        if (StagedEntry* found = findMut(path); found != nullptr) {
            if (!found->exists) {
                if (ignore_missing) return std::size_t{0};
                return std::unexpected("File not found: " + roots_.display(path));
            }
            staged_bytes_ -= found->content.size();
            found->content.clear();
            found->exists = false;
            found->dirty = true;
            return std::size_t{1};
        }

        std::error_code ec;
        const auto lstat = fs::symlink_status(path, ec);
        if (ec || !fs::exists(lstat)) {
            if (ignore_missing) return std::size_t{0};
            return std::unexpected("Path not found: " + roots_.display(path));
        }

        if (fs::is_regular_file(lstat) || fs::is_symlink(lstat)) {
            auto entry = ensureLoaded(path, false, false);
            if (!entry) return std::unexpected(entry.error());
            staged_bytes_ -= (*entry)->content.size();
            (*entry)->content.clear();
            (*entry)->exists = false;
            (*entry)->dirty = true;
            return std::size_t{1};
        }

        if (fs::is_directory(lstat)) {
            if (!recursive) {
                for (const auto& child : fs::directory_iterator(path, ec)) {
                    if (virtuallyExists(stripTrailingSlash(child.path().generic_string()))) {
                        return std::unexpected("Directory is not empty (pass recursive: true): " +
                                               roots_.display(path));
                    }
                }
                if (ec) return std::unexpected("Could not inspect directory: " + ec.message());
                removed_dirs_.push_back(path);
                return std::size_t{1};
            }
            std::vector<std::string> files;
            std::vector<std::string> dirs{path};
            for (auto it = fs::recursive_directory_iterator(path, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) return std::unexpected("Failed walking directory: " + ec.message());
                const std::string child = stripTrailingSlash(it->path().generic_string());
                if (!roots_.contains(child)) {
                    return std::unexpected("Directory entry escapes workspace: " + child);
                }
                const auto child_stat = fs::symlink_status(child, ec);
                if (fs::is_directory(child_stat) && !fs::is_symlink(child_stat)) {
                    dirs.push_back(child);
                } else {
                    files.push_back(child);
                }
                if (files.size() + dirs.size() > max_recursive_rm_entries) {
                    return std::unexpected("Recursive rm exceeds limit (" + std::to_string(max_recursive_rm_entries) +
                                           " entries); use shell if intentional");
                }
            }
            for (const std::string& file : files) {
                auto removed = stageRemove(file, false, true);
                if (!removed) return std::unexpected(removed.error());
            }
            for (std::string& dir : dirs) removed_dirs_.push_back(std::move(dir));
            return files.size() + dirs.size();
        }

        return std::unexpected("Unsupported file type: " + roots_.display(path));
    }

    std::expected<std::size_t, std::string> flush() {
        std::size_t committed = 0;
        for (StagedEntry& entry : entries_) {
            if (!entry.dirty) continue;
            if (entry.exists) {
                if (auto made = ensureParentDirs(parentDir(entry.path)); !made) {
                    return std::unexpected(made.error());
                }
                std::optional<fs::perms> perms;
                if (entry.originally_existed) perms.emplace(entry.original_perms);
                auto written = writeFileAtomic(entry.path, entry.content, perms, temp_seq_);
                if (!written) return std::unexpected(roots_.display(entry.path) + ": " + written.error());
            } else {
                std::error_code ec;
                fs::remove(entry.path, ec);
                if (ec && ec != std::errc::no_such_file_or_directory) {
                    return std::unexpected("Could not remove " + roots_.display(entry.path) + ": " + ec.message());
                }
            }
            entry.dirty = false;
            entry.flushed = true;
            ++committed;
        }

        if (!removed_dirs_.empty()) {
            sortStringsByLength(removed_dirs_, true);
            for (const std::string& dir : removed_dirs_) {
                std::error_code ec;
                fs::remove(dir, ec);
                if (!ec) flushed_removed_dirs_.push_back(dir);
            }
            removed_dirs_.clear();
        }
        return committed;
    }

    RollbackStats rollback() {
        RollbackStats stats;
        sortStringsByLength(flushed_removed_dirs_, false);
        for (const std::string& dir : flushed_removed_dirs_) {
            std::error_code ec;
            fs::create_directories(dir, ec);
        }
        flushed_removed_dirs_.clear();
        removed_dirs_.clear();

        for (StagedEntry& entry : entries_) {
            if (entry.dirty) {
                ++stats.staged_discarded;
                entry.dirty = false;
            }
            if (!entry.flushed) continue;
            std::error_code ec;
            if (entry.originally_existed) {
                fs::create_directories(parentDir(entry.path), ec);
                ec.clear();
                if (entry.original_is_symlink) {
                    fs::remove(entry.path, ec);
                    ec.clear();
                    fs::create_symlink(entry.original_symlink_target, entry.path, ec);
                } else {
                    const auto restored =
                        writeFileAtomic(entry.path, entry.original_content, entry.original_perms, temp_seq_);
                    (void)restored;
                }
            } else {
                fs::remove(entry.path, ec);
            }
            entry.flushed = false;
            ++stats.flushed_restored;
        }

        for (const std::string& created_dir : std::ranges::reverse_view(created_dirs_)) {
            std::error_code ec;
            fs::remove(created_dir, ec);
        }
        created_dirs_.clear();
        entries_.clear();
        staged_bytes_ = 0;
        backup_bytes_ = 0;
        return stats;
    }

    [[nodiscard]] std::size_t flushedCount() const noexcept {
        std::size_t count = 0;
        for (const StagedEntry& entry : entries_) {
            if (entry.flushed) ++count;
        }
        return count;
    }

private:
    std::expected<void, std::string> ensureParentDirs(const std::string& dir) {
        if (dir.empty()) return {};
        std::error_code ec;
        if (fs::exists(dir, ec)) {
            if (!fs::is_directory(dir, ec)) {
                return std::unexpected("Parent path is not a directory: " + roots_.display(dir));
            }
            return {};
        }
        std::vector<std::string> missing;
        std::string cursor = dir;
        while (!cursor.empty() && !fs::exists(cursor, ec)) {
            if (!roots_.contains(cursor)) {
                return std::unexpected("Parent directory escapes workspace: " + cursor);
            }
            missing.push_back(cursor);
            const std::string parent = parentDir(cursor);
            if (parent == cursor) break;
            cursor = parent;
        }
        for (const std::string& missing_dir : std::ranges::reverse_view(missing)) {
            ec.clear();
            if (!fs::create_directory(missing_dir, ec) && ec) {
                return std::unexpected("Could not create directory " + roots_.display(missing_dir) + ": " +
                                       ec.message());
            }
            created_dirs_.push_back(missing_dir);
        }
        return {};
    }

    const WorkspaceRoots& roots_;
    const CodeModeOptions& options_;
    std::vector<StagedEntry> entries_;
    std::vector<std::string> created_dirs_;
    std::vector<std::string> removed_dirs_;
    std::vector<std::string> flushed_removed_dirs_;
    std::size_t staged_bytes_ = 0;
    std::size_t backup_bytes_ = 0;
    std::uint64_t temp_seq_ = 0;
};

struct EditSpec {
    std::string old_text;
    std::string new_text;
    bool replace_all = false;
};

const std::string* findBlob(const StringPairs& blobs, const std::string_view key) noexcept {
    for (const auto& [name, val] : blobs) {
        if (name == key) return &val;
    }
    return nullptr;
}

const std::vector<std::string>* findFileList(const FileListMap& lists, const std::string_view key) noexcept {
    for (const auto& [name, files] : lists) {
        if (name == key) return &files;
    }
    return nullptr;
}

void setFileList(FileListMap& lists, const std::string_view key, std::vector<std::string> files) {
    for (auto& [name, existing] : lists) {
        if (name == key) {
            existing = std::move(files);
            return;
        }
    }
    lists.emplace_back(std::string(key), std::move(files));
}

std::expected<std::string, std::string> resolveTextOrBlob(const std::string_view obj, const std::string_view text_key,
                                                          const std::string_view blob_key, const StringPairs& blobs) {
    auto text = json::nullableJsonStringMember(obj, text_key);
    if (!text) return std::unexpected(text.error());
    auto blob = json::nullableJsonStringMember(obj, blob_key);
    if (!blob) return std::unexpected(blob.error());
    if (*text && *blob) {
        return std::unexpected("Specify either '" + std::string(text_key) + "' or '" + std::string(blob_key) +
                               "', not both");
    }
    if (*blob) {
        const std::string* found = findBlob(blobs, **blob);
        if (found == nullptr) return std::unexpected("Unknown blob '" + **blob + "'");
        return *found;
    }
    if (*text) return std::move(**text);
    return std::unexpected("Missing required '" + std::string(text_key) + "' or '" + std::string(blob_key) + "'");
}

std::expected<EditSpec, std::string> parseSingleEditSpec(const std::string_view obj, const StringPairs& blobs) {
    auto old_text = resolveTextOrBlob(obj, "old", "old_blob", blobs);
    if (!old_text) return std::unexpected(old_text.error());
    if (old_text->empty()) return std::unexpected("edit 'old' text cannot be empty");
    auto new_text = resolveTextOrBlob(obj, "new", "new_blob", blobs);
    if (!new_text) return std::unexpected(new_text.error());
    auto replace_all = json::jsonBoolMember(obj, "replace_all");
    if (!replace_all) return std::unexpected(replace_all.error());
    return EditSpec{
        .old_text = std::move(*old_text),
        .new_text = std::move(*new_text),
        .replace_all = replace_all->value_or(false),
    };
}

std::expected<std::vector<EditSpec>, std::string> parseEditSpecs(const std::string_view op_json,
                                                                 const StringPairs& blobs) {
    auto edits_member = json::findJsonMember(op_json, "edits");
    if (!edits_member) return std::unexpected(edits_member.error());

    std::vector<EditSpec> specs;
    if (*edits_member && **edits_member != "null") {
        auto elements = json::jsonArrayElements(**edits_member);
        if (!elements) return std::unexpected(elements.error());
        if (elements->empty()) return std::unexpected("edit.edits array cannot be empty");
        for (const std::string_view item : *elements) {
            auto spec = parseSingleEditSpec(item, blobs);
            if (!spec) return std::unexpected(spec.error());
            specs.push_back(std::move(*spec));
        }
        return specs;
    }

    auto spec = parseSingleEditSpec(op_json, blobs);
    if (!spec) return std::unexpected(spec.error());
    specs.push_back(std::move(*spec));
    return specs;
}

struct ApplyEditsOutcome {
    std::string updated;
    std::size_t replacements = 0;
    std::size_t added_lines = 0;
    std::size_t removed_lines = 0;
};

std::expected<ApplyEditsOutcome, std::string> applyEditSpecs(const std::string_view original,
                                                             const std::vector<EditSpec>& specs,
                                                             const std::string_view display_path,
                                                             const bool skip_unmatched) {
    std::string current(original);
    std::size_t total_replacements = 0;
    std::size_t total_added = 0;
    std::size_t total_removed = 0;

    for (const EditSpec& spec : specs) {
        std::size_t count = 0;
        std::size_t pos = 0;
        while ((pos = current.find(spec.old_text, pos)) != std::string::npos) {
            ++count;
            pos += spec.old_text.size();
            if (!spec.replace_all && count > 1) break;
        }
        if (count == 0) {
            if (skip_unmatched) continue;
            return std::unexpected("old text not found in " + std::string(display_path));
        }
        if (count > 1 && !spec.replace_all) {
            return std::unexpected("old text matched multiple times in " + std::string(display_path) +
                                   "; provide more context or set replace_all: true");
        }
        const auto [spec_added, spec_removed] = countDiffLines(spec.old_text, spec.new_text);
        if (spec.replace_all) {
            const bool single_line = !spec.old_text.contains('\n') && !spec.new_text.contains('\n');
            std::size_t last_line_key = std::string::npos;
            std::string next;
            next.reserve(current.size());
            std::size_t cursor = 0;
            while ((pos = current.find(spec.old_text, cursor)) != std::string::npos) {
                next.append(current, cursor, pos - cursor);
                next.append(spec.new_text);
                cursor = pos + spec.old_text.size();
                ++total_replacements;
                const std::size_t nl = current.rfind('\n', pos);
                const std::size_t line_key = (nl == std::string::npos) ? 0 : nl + 1;
                if (!single_line || line_key != last_line_key) {
                    total_added += spec_added;
                    total_removed += spec_removed;
                    last_line_key = line_key;
                }
            }
            next.append(current, cursor, current.size() - cursor);
            current = std::move(next);
        } else {
            const std::size_t match = current.find(spec.old_text);
            current.replace(match, spec.old_text.size(), spec.new_text);
            ++total_replacements;
            total_added += spec_added;
            total_removed += spec_removed;
        }
    }
    return ApplyEditsOutcome{
        .updated = std::move(current),
        .replacements = total_replacements,
        .added_lines = total_added,
        .removed_lines = total_removed,
    };
}

struct GlobResult {
    std::vector<std::string> paths;
    bool truncated = false;
};

GlobResult collectGlobPaths(const WorkspaceRoots& roots, const StagingLayer& staging, const std::string& base_dir,
                            const std::string_view pattern) {
    const std::vector<std::string> expanded = expandGlobBraces(pattern);
    GlobResult result;

    std::error_code ec;
    if (fs::is_directory(base_dir, ec)) {
        for (auto it = fs::recursive_directory_iterator(base_dir, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            const std::string entry_path = stripTrailingSlash(it->path().generic_string());
            const auto lstat = fs::symlink_status(entry_path, ec);
            if (ec) {
                ec.clear();
                continue;
            }
            if (fs::is_directory(lstat) && !fs::is_symlink(lstat)) {
                if (isSkippedDir(baseName(entry_path))) it.disable_recursion_pending();
                continue;
            }
            if (!fs::is_regular_file(lstat)) continue;
            if (!roots.contains(entry_path) || !staging.virtuallyExists(entry_path)) continue;

            if (matchGlob(expanded, relativeToBase(entry_path, base_dir))) {
                result.paths.push_back(entry_path);
                if (result.paths.size() >= max_glob_matches) {
                    result.truncated = true;
                    break;
                }
            }
        }
    }

    if (!result.truncated) {
        for (const StagingLayer::StagedEntry& entry : staging.entries()) {
            if (!entry.exists || !isWithinRootString(entry.path, base_dir)) continue;
            if (matchGlob(expanded, relativeToBase(entry.path, base_dir))) {
                result.paths.push_back(entry.path);
                if (result.paths.size() >= max_glob_matches) {
                    result.truncated = true;
                    break;
                }
            }
        }
    }

    sortAndUniqueStrings(result.paths);
    return result;
}

struct TargetSelection {
    std::vector<std::string> paths;
    bool multi = false;
};

std::expected<TargetSelection, std::string> resolveTargetPaths(const std::string_view op_json,
                                                               const WorkspaceRoots& roots, const StagingLayer& staging,
                                                               const FileListMap& named_files,
                                                               const bool parent_only = false) {
    auto single = json::nullableJsonStringMember(op_json, "path");
    if (!single) return std::unexpected(single.error());
    auto paths_member = json::findJsonMember(op_json, "paths");
    if (!paths_member) return std::unexpected(paths_member.error());
    auto glob_pat = json::nullableJsonStringMember(op_json, "glob");
    if (!glob_pat) return std::unexpected(glob_pat.error());
    auto files_from = json::nullableJsonStringMember(op_json, "files_from");
    if (!files_from) return std::unexpected(files_from.error());

    const bool has_paths = (*paths_member && **paths_member != "null");
    const int selectors = (*single ? 1 : 0) + (has_paths ? 1 : 0) + (*glob_pat ? 1 : 0) + (*files_from ? 1 : 0);
    if (selectors == 0) return std::unexpected("Missing target ('path', 'paths', 'glob', or 'files_from')");
    if (selectors > 1) return std::unexpected("Specify only one of 'path', 'paths', 'glob', or 'files_from'");

    if (*single) {
        auto resolved = roots.resolve(**single, parent_only);
        if (!resolved) return std::unexpected(resolved.error());
        return TargetSelection{.paths = {std::move(*resolved)}, .multi = false};
    }

    if (has_paths) {
        auto elements = json::jsonArrayElements(**paths_member);
        if (!elements) return std::unexpected(elements.error());
        if (elements->empty()) return std::unexpected("'paths' array cannot be empty");
        std::vector<std::string> out;
        out.reserve(elements->size());
        for (const std::string_view item : *elements) {
            auto str = json::string(item);
            if (!str) return std::unexpected("'paths' elements must be strings");
            auto resolved = roots.resolve(*str, parent_only);
            if (!resolved) return std::unexpected(resolved.error());
            out.push_back(std::move(*resolved));
        }
        return TargetSelection{.paths = std::move(out), .multi = true};
    }

    if (*glob_pat) {
        GlobResult globbed = collectGlobPaths(roots, staging, roots.primary(), **glob_pat);
        return TargetSelection{.paths = std::move(globbed.paths), .multi = true};
    }

    if (!*files_from) {
        return std::unexpected("Missing target ('path', 'paths', 'glob', or 'files_from')");
    }
    const std::vector<std::string>* found = findFileList(named_files, **files_from);
    if (found == nullptr) return std::unexpected("Unknown files_from reference '" + **files_from + "'");
    return TargetSelection{.paths = *found, .multi = true};
}

struct RegexGuard {
    regex_t rx{};
    bool compiled = false;

    RegexGuard() = default;
    RegexGuard(const RegexGuard&) = delete;
    RegexGuard& operator=(const RegexGuard&) = delete;
    RegexGuard(RegexGuard&&) = delete;
    RegexGuard& operator=(RegexGuard&&) = delete;
    ~RegexGuard() {
        if (compiled) ::regfree(&rx);
    }

    std::expected<void, std::string> compile(const std::string& pattern, const bool case_insensitive) {
        const int flags = REG_EXTENDED | REG_NOSUB | (case_insensitive ? REG_ICASE : 0);
        const int err = ::regcomp(&rx, pattern.c_str(), flags);
        if (err != 0) {
            std::array<char, 256> buf{};
            (void)::regerror(err, &rx, buf.data(), buf.size());
            return std::unexpected("Invalid regex '" + pattern + "': " + std::string(buf.data()));
        }
        compiled = true;
        return {};
    }

    [[nodiscard]] bool matches(const std::string& line) const noexcept {
        return compiled && ::regexec(&rx, line.c_str(), 0, nullptr, 0) == 0;
    }
};

struct ShellRunResult {
    int exit_code = 0;
    bool timed_out = false;
    long elapsed_ms = 0;
    std::string output;
};

std::expected<ShellRunResult, std::string> runShellCommand(const std::string& command, const std::string& cwd,
                                                           const long timeout_ms) {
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

        if (::chdir(cwd.c_str()) != 0) {
            const char* msg = "codemode: chdir failed\n";
            [[maybe_unused]] const ssize_t ignored = ::write(STDERR_FILENO, msg, std::strlen(msg));
            std::_Exit(126);
        }
        std::string sh_arg0 = "sh";
        std::string sh_flag = "-c";
        std::string sh_cmd = command;
        std::array<char*, 4> argv = {sh_arg0.data(), sh_flag.data(), sh_cmd.data(), nullptr};
        ::execv("/bin/sh", argv.data());
        const char* msg = "codemode: failed to exec /bin/sh\n";
        [[maybe_unused]] const ssize_t ignored = ::write(STDERR_FILENO, msg, std::strlen(msg));
        std::_Exit(127);
    }

    ::close(pipe_fds[1]);
    const int fd = pipe_fds[0];
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl() is variadic by specification.
    const int flags = ::fcntl(fd, F_GETFL, 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl() is variadic by specification.
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    const auto deadline = start + std::chrono::milliseconds(timeout_ms);
    std::string output;
    bool truncated = false;
    bool timed_out = false;
    bool pipe_open = true;
    int status = 0;
    bool reaped = false;

    std::array<char, 4096> buffer{};
    while (pipe_open || !reaped) {
        const auto now = std::chrono::steady_clock::now();
        if (!timed_out && now >= deadline) {
            timed_out = true;
            (void)::kill(-pid, SIGTERM);
            const auto kill_deadline = now + std::chrono::milliseconds(200);
            while (std::chrono::steady_clock::now() < kill_deadline) {
                if (::waitpid(pid, &status, WNOHANG) == pid) {
                    reaped = true;
                    break;
                }
                ::poll(nullptr, 0, 20);
            }
            if (!reaped) {
                (void)::kill(-pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                reaped = true;
            }
            break;
        }

        if (pipe_open) {
            const auto remaining_ms =
                std::max<long>(1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<long>(remaining_ms, 50)));
            if (ready > 0) {
                for (;;) {
                    const ssize_t n = ::read(fd, buffer.data(), buffer.size());
                    if (n > 0) {
                        output.append(buffer.data(), static_cast<std::size_t>(n));
                        if (output.size() > max_shell_output_bytes) {
                            output.erase(0, output.size() - max_shell_output_bytes);
                            truncated = true;
                        }
                        continue;
                    }
                    const bool would_block = errno == EAGAIN || errno == EINTR
#if EWOULDBLOCK != EAGAIN
                                             || errno == EWOULDBLOCK
#endif
                        ;
                    if (n == 0 || !would_block) {
                        pipe_open = false;
                    }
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

    if (truncated) output = "[earlier output truncated]\n" + output;

    int exit_code = 1;
    if (timed_out) {
        exit_code = 124;
    } else if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exit_code = 128 + WTERMSIG(status);
    }

    const long elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    return ShellRunResult{
        .exit_code = exit_code,
        .timed_out = timed_out,
        .elapsed_ms = elapsed,
        .output = std::move(output),
    };
}

class BatchRunner {
public:
    explicit BatchRunner(const CodeModeOptions& options)
        : options_(options),
          roots_(options),
          staging_(roots_, options),
          started_at_(std::chrono::steady_clock::now()) {}

    CodeModeResult run(const std::string_view arguments_json) {
        auto atomic_opt = json::jsonBoolMember(arguments_json, "atomic");
        if (!atomic_opt) return failBeforeOps(atomic_opt.error());
        const bool atomic = atomic_opt->value_or(true);

        auto rollback_shell_opt = json::jsonBoolMember(arguments_json, "rollback_on_shell_fail");
        if (!rollback_shell_opt) return failBeforeOps(rollback_shell_opt.error());
        const bool rollback_on_shell_fail = rollback_shell_opt->value_or(false);

        auto batch_timeout_opt = json::jsonIntMember(arguments_json, "timeout_ms");
        if (!batch_timeout_opt) return failBeforeOps(batch_timeout_opt.error());
        const long batch_timeout_ms = std::clamp<long>(batch_timeout_opt->value_or(options_.max_batch_timeout_ms),
                                                       min_timeout_ms, max_timeout_ms);
        deadline_ = started_at_ + std::chrono::milliseconds(batch_timeout_ms);

        auto blobs_member = json::findJsonMember(arguments_json, "blobs");
        if (!blobs_member) return failBeforeOps(blobs_member.error());
        if (*blobs_member && **blobs_member != "null") {
            auto members = json::jsonObjectMembers(**blobs_member);
            if (!members) return failBeforeOps("Invalid 'blobs' object: " + members.error());
            for (const auto& [key, raw_val] : *members) {
                auto decoded = json::string(raw_val);
                if (!decoded) return failBeforeOps("Blob '" + key + "' must be a JSON string");
                blobs_.emplace_back(key, std::move(*decoded));
            }
        }

        auto ops_member = json::findJsonMember(arguments_json, "ops");
        if (!ops_member) return failBeforeOps(ops_member.error());
        if (!*ops_member || **ops_member == "null") return failBeforeOps("Missing required 'ops' array");
        auto ops = json::jsonArrayElements(**ops_member);
        if (!ops) return failBeforeOps("Invalid 'ops' array: " + ops.error());
        if (ops->empty()) return failBeforeOps("'ops' array cannot be empty");
        const std::size_t max_ops = std::min(options_.max_ops, max_ops_hard_cap);
        if (ops->size() > max_ops) {
            return failBeforeOps("Too many operations (" + std::to_string(ops->size()) + " > " +
                                 std::to_string(max_ops) + ")");
        }

        for (std::size_t idx = 0; idx < ops->size(); ++idx) {
            if (std::chrono::steady_clock::now() >= deadline_) {
                trace_.push_back("✗ batch timed out before op #" + std::to_string(idx + 1));
                return finishError(atomic, true);
            }
            const std::string_view op_json = (*ops)[idx];
            auto op_name = json::requiredJsonString(op_json, "op");
            if (!op_name) {
                trace_.push_back("✗ op #" + std::to_string(idx + 1) + ": " + op_name.error());
                return finishError(atomic, true);
            }

            bool is_shell_fail = false;
            std::expected<void, std::string> status;
            if (*op_name == "read") {
                status = runRead(op_json);
            } else if (*op_name == "edit") {
                status = runEdit(op_json);
            } else if (*op_name == "write") {
                status = runWrite(op_json);
            } else if (*op_name == "rm") {
                status = runRm(op_json);
            } else if (*op_name == "glob") {
                status = runGlob(op_json);
            } else if (*op_name == "grep") {
                status = runGrep(op_json);
            } else if (*op_name == "shell") {
                status = runShell(op_json, is_shell_fail);
            } else {
                status = std::unexpected("Unknown op '" + *op_name +
                                         "' (expected read, edit, write, rm, glob, grep, or shell)");
            }

            if (!status) {
                if (!is_shell_fail) trace_.push_back("✗ " + *op_name + ": " + status.error());
                const bool should_rollback = is_shell_fail ? rollback_on_shell_fail : atomic;
                return finishError(should_rollback, !is_shell_fail);
            }
        }

        if (auto committed = staging_.flush(); !committed) {
            trace_.push_back("✗ commit: " + committed.error());
            return finishError(atomic, true);
        }
        return {.ok = true, .text = assembleOutput()};
    }

private:
    static CodeModeResult failBeforeOps(const std::string_view message) {
        return {.ok = false, .text = "✗ " + std::string(message)};
    }

    CodeModeResult finishError(const bool do_rollback, const bool file_op_failure) {
        if (do_rollback) {
            const StagingLayer::RollbackStats stats = staging_.rollback();
            if (stats.flushed_restored > 0) {
                trace_.push_back("↺ rolled back " + std::to_string(stats.flushed_restored) + " committed change(s)");
            } else if (stats.staged_discarded > 0) {
                trace_.push_back("↺ rolled back " + std::to_string(stats.staged_discarded) +
                                 " staged change(s); disk untouched");
            }
        } else if (!file_op_failure) {
            if (const std::size_t kept = staging_.flushedCount(); kept > 0) {
                trace_.push_back("↺ kept " + std::to_string(kept) + " committed change(s) before failed shell");
            }
        }
        return {.ok = false, .text = assembleOutput()};
    }

    void appendSection(const std::string_view heading, const std::string_view body) {
        if (body.empty()) return;
        std::string block;
        block.reserve(heading.size() + body.size() + 12);
        block += "--- ";
        block += heading;
        block += " ---\n";
        block += body;
        if (block.back() != '\n') block += '\n';
        sections_.push_back(std::move(block));
    }

    [[nodiscard]] std::string assembleOutput() const {
        std::string out;
        for (std::size_t idx = 0; idx < trace_.size(); ++idx) {
            if (idx != 0) out += '\n';
            out += trace_[idx];
        }
        if (sections_.empty()) return out;

        const std::size_t budget = options_.max_output_bytes;
        if (out.size() + 2 >= budget) return out;

        out += "\n\n";
        bool truncated = false;
        for (std::size_t idx = 0; idx < sections_.size(); ++idx) {
            const std::string& section = sections_[idx];
            if (idx != 0 && out.size() + 1 < budget) out += '\n';
            if (out.size() + section.size() <= budget) {
                out += section;
            } else {
                const std::size_t room = budget > out.size() + 24 ? budget - out.size() - 24 : 0;
                if (room > 0) out.append(section, 0, room);
                truncated = true;
                break;
            }
        }
        while (!out.empty() && out.back() == '\n') out.pop_back();
        if (truncated) out += "\n[output truncated]";
        return out;
    }

    std::expected<void, std::string> runRead(const std::string_view op_json) {
        auto targets = resolveTargetPaths(op_json, roots_, staging_, named_files_);
        if (!targets) return std::unexpected(targets.error());
        auto start_opt = json::jsonIntMember(op_json, "start_line");
        if (!start_opt) return std::unexpected(start_opt.error());
        auto end_opt = json::jsonIntMember(op_json, "end_line");
        if (!end_opt) return std::unexpected(end_opt.error());
        auto silent_opt = json::jsonBoolMember(op_json, "silent");
        if (!silent_opt) return std::unexpected(silent_opt.error());
        const bool silent = silent_opt->value_or(false);

        const std::size_t start_line = static_cast<std::size_t>(std::max<std::int64_t>(1, start_opt->value_or(1)));
        const auto& requested_end = *end_opt;
        const std::size_t end_line = requested_end ? static_cast<std::size_t>(std::max<std::int64_t>(1, *requested_end))
                                                   : std::numeric_limits<std::size_t>::max();
        if (end_line < start_line) {
            return std::unexpected("read end_line cannot be less than start_line");
        }

        if (targets->paths.empty()) {
            trace_.emplace_back("✓ read (0 matching files)");
            return {};
        }

        for (const std::string& path : targets->paths) {
            auto text = staging_.readText(path);
            if (!text) return std::unexpected(text.error());

            std::string body;
            std::size_t total_lines = 0;
            std::size_t shown_first = 0;
            std::size_t shown_last = 0;
            bool body_truncated = false;
            for (std::size_t pos = 0; pos < text->size();) {
                ++total_lines;
                const std::size_t nl = text->find('\n', pos);
                const std::size_t line_end = nl == std::string::npos ? text->size() : nl;
                const std::size_t next_pos = nl == std::string::npos ? text->size() : nl + 1;
                if (total_lines >= start_line && total_lines <= end_line) {
                    std::string_view line = std::string_view(*text).substr(pos, line_end - pos);
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    const std::string numbered = std::to_string(total_lines) + ": " + std::string(line) + "\n";
                    if (body.size() + numbered.size() > max_read_output_bytes) {
                        body_truncated = true;
                        break;
                    }
                    if (shown_first == 0) shown_first = total_lines;
                    shown_last = total_lines;
                    body += numbered;
                }
                pos = next_pos;
            }
            if (body_truncated) {
                total_lines = countLines(*text);
                body += "[truncated]\n";
            }

            const std::string rel = roots_.display(path);
            std::string summary = "✓ read " + rel;
            if (shown_first > 0) {
                summary += " (lines " + std::to_string(shown_first) + "-" + std::to_string(shown_last) + " of " +
                           std::to_string(total_lines) + ")";
            } else {
                summary += " (" + std::to_string(total_lines) + " lines)";
            }
            trace_.push_back(std::move(summary));
            if (!silent && !body.empty()) appendSection("read " + rel, body);
        }
        return {};
    }

    std::expected<void, std::string> runEdit(const std::string_view op_json) {
        auto targets = resolveTargetPaths(op_json, roots_, staging_, named_files_);
        if (!targets) return std::unexpected(targets.error());
        auto specs = parseEditSpecs(op_json, blobs_);
        if (!specs) return std::unexpected(specs.error());
        auto as_name = json::nullableJsonStringMember(op_json, "as");
        if (!as_name) return std::unexpected(as_name.error());

        if (targets->paths.empty()) return std::unexpected("edit matched 0 target files");

        std::vector<std::string> modified;
        for (const std::string& path : targets->paths) {
            const std::string rel = roots_.display(path);
            auto loaded = staging_.readText(path);
            if (!loaded) {
                if (targets->multi) continue;
                return std::unexpected(loaded.error());
            }
            auto applied = applyEditSpecs(*loaded, *specs, rel, targets->multi);
            if (!applied) return std::unexpected(applied.error());
            if (applied->replacements == 0) continue;

            auto staged = staging_.stageWrite(path, std::move(applied->updated));
            if (!staged) return std::unexpected(staged.error());

            trace_.push_back("✓ edit " + rel + " (+" + std::to_string(applied->added_lines) + " -" +
                             std::to_string(applied->removed_lines) + ")");
            modified.push_back(path);
        }

        if (modified.empty()) return std::unexpected("old text not found in any target file");
        if (*as_name && !(*as_name)->empty()) setFileList(named_files_, **as_name, std::move(modified));
        return {};
    }

    std::expected<void, std::string> runWrite(const std::string_view op_json) {
        auto raw_path = json::requiredJsonString(op_json, "path");
        if (!raw_path) return std::unexpected(raw_path.error());
        auto resolved = roots_.resolve(*raw_path);
        if (!resolved) return std::unexpected(resolved.error());
        auto content = resolveTextOrBlob(op_json, "content", "content_blob", blobs_);
        if (!content) return std::unexpected(content.error());

        const std::string rel = roots_.display(*resolved);
        const bool existed = staging_.virtuallyExists(*resolved);
        std::optional<std::string> previous;
        if (existed) {
            if (auto old = staging_.readText(*resolved); old) previous = std::move(*old);
        }
        const std::size_t lines = countLines(*content);
        const std::string line_unit = lines == 1 ? " line, " : " lines, ";
        std::string detail;
        if (!existed) {
            detail = std::to_string(lines) + line_unit + "created";
        } else if (previous) {
            const auto [added, removed] = countDiffLines(*previous, *content);
            detail = std::to_string(lines) + line_unit + "+" + std::to_string(added) + " -" + std::to_string(removed);
        } else {
            detail = std::to_string(lines) + line_unit + "updated";
        }

        auto staged = staging_.stageWrite(*resolved, std::move(*content));
        if (!staged) return std::unexpected(staged.error());
        trace_.push_back("✓ write " + rel + " (" + detail + ")");
        return {};
    }

    std::expected<void, std::string> runRm(const std::string_view op_json) {
        auto targets = resolveTargetPaths(op_json, roots_, staging_, named_files_, true);
        if (!targets) return std::unexpected(targets.error());
        auto recursive_opt = json::jsonBoolMember(op_json, "recursive");
        if (!recursive_opt) return std::unexpected(recursive_opt.error());
        auto ignore_opt = json::jsonBoolMember(op_json, "ignore_missing");
        if (!ignore_opt) return std::unexpected(ignore_opt.error());

        const bool recursive = recursive_opt->value_or(false);
        const bool ignore_missing = ignore_opt->value_or(false);

        if (targets->paths.empty()) {
            trace_.emplace_back("✓ rm (0 matching files)");
            return {};
        }

        for (const std::string& path : targets->paths) {
            auto count = staging_.stageRemove(path, recursive, ignore_missing);
            if (!count) return std::unexpected(count.error());
            const std::string rel = roots_.display(path);
            if (*count == 0) {
                trace_.push_back("✓ rm " + rel + " (not present)");
            } else if (*count == 1) {
                trace_.push_back("✓ rm " + rel);
            } else {
                trace_.push_back("✓ rm " + rel + " (" + std::to_string(*count) + " entries)");
            }
        }
        return {};
    }

    std::expected<void, std::string> runGlob(const std::string_view op_json) {
        auto pattern = json::requiredJsonString(op_json, "pattern");
        if (!pattern) return std::unexpected(pattern.error());
        auto base_opt = json::nullableJsonStringMember(op_json, "path");
        if (!base_opt) return std::unexpected(base_opt.error());
        auto as_name = json::nullableJsonStringMember(op_json, "as");
        if (!as_name) return std::unexpected(as_name.error());
        auto silent_opt = json::jsonBoolMember(op_json, "silent");
        if (!silent_opt) return std::unexpected(silent_opt.error());

        std::string base_dir = roots_.primary();
        if (*base_opt && !(*base_opt)->empty()) {
            auto resolved = roots_.resolve(**base_opt);
            if (!resolved) return std::unexpected(resolved.error());
            base_dir = std::move(*resolved);
        }

        GlobResult result = collectGlobPaths(roots_, staging_, base_dir, *pattern);
        std::string body;
        for (const std::string& p : result.paths) body += roots_.display(p) + "\n";
        if (result.truncated) body += "[truncated at " + std::to_string(max_glob_matches) + " matches]\n";

        trace_.push_back("✓ glob " + *pattern + " (" + std::to_string(result.paths.size()) +
                         (result.paths.size() == 1 ? " match)" : " matches)"));
        if (!silent_opt->value_or(false) && !body.empty()) appendSection("glob " + *pattern, body);
        if (*as_name && !(*as_name)->empty()) setFileList(named_files_, **as_name, std::move(result.paths));
        return {};
    }

    std::expected<void, std::string> runGrep(const std::string_view op_json) {
        auto pattern = json::requiredJsonString(op_json, "pattern");
        if (!pattern) return std::unexpected(pattern.error());
        if (pattern->empty()) return std::unexpected("grep pattern cannot be empty");
        auto path_opt = json::nullableJsonStringMember(op_json, "path");
        if (!path_opt) return std::unexpected(path_opt.error());
        auto glob_opt = json::nullableJsonStringMember(op_json, "glob");
        if (!glob_opt) return std::unexpected(glob_opt.error());
        auto files_from = json::nullableJsonStringMember(op_json, "files_from");
        if (!files_from) return std::unexpected(files_from.error());
        auto fixed_opt = json::jsonBoolMember(op_json, "fixed");
        if (!fixed_opt) return std::unexpected(fixed_opt.error());
        auto icase_opt = json::jsonBoolMember(op_json, "case_insensitive");
        if (!icase_opt) return std::unexpected(icase_opt.error());
        auto max_opt = json::jsonUnsignedMember(op_json, "max_matches");
        if (!max_opt) return std::unexpected(max_opt.error());
        auto as_name = json::nullableJsonStringMember(op_json, "as");
        if (!as_name) return std::unexpected(as_name.error());
        auto silent_opt = json::jsonBoolMember(op_json, "silent");
        if (!silent_opt) return std::unexpected(silent_opt.error());

        const bool fixed = fixed_opt->value_or(false);
        const bool icase = icase_opt->value_or(false);
        const std::size_t max_matches = static_cast<std::size_t>(
            std::clamp<std::uint64_t>(max_opt->value_or(default_grep_matches), 1, max_grep_matches_cap));

        RegexGuard regex;
        const std::string needle = icase ? toLowerAscii(*pattern) : *pattern;
        if (!fixed) {
            if (auto compiled = regex.compile(*pattern, icase); !compiled) return std::unexpected(compiled.error());
        }

        std::vector<std::string> candidates;
        if (*files_from) {
            const std::vector<std::string>* found = findFileList(named_files_, **files_from);
            if (found == nullptr) return std::unexpected("Unknown files_from reference '" + **files_from + "'");
            candidates = *found;
        } else {
            std::string base = roots_.primary();
            if (*path_opt && !(*path_opt)->empty()) {
                auto resolved = roots_.resolve(**path_opt);
                if (!resolved) return std::unexpected(resolved.error());
                base = std::move(*resolved);
            }
            std::error_code ec;
            if (fs::is_regular_file(base, ec) || (staging_.find(base) != nullptr && staging_.virtuallyExists(base))) {
                candidates.push_back(base);
            } else {
                std::string file_glob = (*glob_opt && !(*glob_opt)->empty()) ? **glob_opt : std::string("**/*");
                if (!file_glob.contains('/')) file_glob = "**/" + file_glob;
                candidates = collectGlobPaths(roots_, staging_, base, file_glob).paths;
            }
        }

        std::string body;
        std::size_t match_count = 0;
        bool truncated = false;
        std::vector<std::string> matched_files;

        for (const std::string& file : candidates) {
            auto text = staging_.readText(file);
            if (!text) continue;

            const std::string rel = roots_.display(file);
            bool file_matched = false;
            std::size_t line_no = 0;
            for (std::size_t pos = 0; pos < text->size();) {
                ++line_no;
                const std::size_t nl = text->find('\n', pos);
                const std::size_t line_end = nl == std::string::npos ? text->size() : nl;
                const std::size_t next_pos = nl == std::string::npos ? text->size() : nl + 1;

                std::string_view raw_line = std::string_view(*text).substr(pos, line_end - pos);
                if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);

                bool hit = false;
                if (fixed) {
                    hit = icase ? toLowerAscii(raw_line).contains(needle) : raw_line.contains(needle);
                } else {
                    const std::string line_copy(raw_line);
                    hit = regex.matches(line_copy);
                }

                if (hit) {
                    if (!file_matched) {
                        file_matched = true;
                        matched_files.push_back(file);
                    }
                    ++match_count;
                    body += rel + ":" + std::to_string(line_no) + ": ";
                    if (raw_line.size() > max_grep_line_chars) {
                        body.append(raw_line.substr(0, max_grep_line_chars));
                        body += "...";
                    } else {
                        body.append(raw_line);
                    }
                    body += '\n';
                    if (match_count >= max_matches) {
                        truncated = true;
                        break;
                    }
                }
                pos = next_pos;
            }
            if (truncated) break;
        }

        if (truncated) body += "[stopped at max_matches=" + std::to_string(max_matches) + "]\n";
        trace_.push_back("✓ grep \"" + compactSingleLine(*pattern, 32) + "\" (" + std::to_string(match_count) +
                         (match_count == 1 ? " match in " : " matches in ") + std::to_string(matched_files.size()) +
                         (matched_files.size() == 1 ? " file)" : " files)"));
        if (!silent_opt->value_or(false) && !body.empty()) {
            appendSection("grep " + compactSingleLine(*pattern, 32), body);
        }
        if (*as_name && !(*as_name)->empty()) setFileList(named_files_, **as_name, std::move(matched_files));
        return {};
    }

    std::expected<void, std::string> runShell(const std::string_view op_json, bool& is_shell_fail) {
        auto command = json::requiredJsonString(op_json, "command");
        if (!command) return std::unexpected(command.error());
        if (command->empty()) return std::unexpected("shell command cannot be empty");
        auto cwd_opt = json::nullableJsonStringMember(op_json, "cwd");
        if (!cwd_opt) return std::unexpected(cwd_opt.error());
        auto timeout_opt = json::jsonIntMember(op_json, "timeout_ms");
        if (!timeout_opt) return std::unexpected(timeout_opt.error());
        auto allow_fail_opt = json::jsonBoolMember(op_json, "allow_fail");
        if (!allow_fail_opt) return std::unexpected(allow_fail_opt.error());
        auto silent_opt = json::jsonBoolMember(op_json, "silent");
        if (!silent_opt) return std::unexpected(silent_opt.error());

        std::string cwd = roots_.primary();
        if (*cwd_opt && !(*cwd_opt)->empty()) {
            auto resolved = roots_.resolve(**cwd_opt);
            if (!resolved) return std::unexpected(resolved.error());
            cwd = std::move(*resolved);
        }

        if (auto committed = staging_.flush(); !committed) {
            return std::unexpected("commit before shell failed: " + committed.error());
        }

        const long remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now()).count();
        if (remaining_ms <= 0) return std::unexpected("Batch timeout reached before shell command");
        const long requested_ms =
            std::clamp<long>(timeout_opt->value_or(options_.default_shell_timeout_ms), min_timeout_ms, max_timeout_ms);
        const long effective_ms = std::min(requested_ms, remaining_ms);

        auto ran = runShellCommand(*command, cwd, effective_ms);
        if (!ran) return std::unexpected(ran.error());

        const std::string label = compactSingleLine(*command, 56);
        const bool allow_fail = allow_fail_opt->value_or(false);
        const bool silent = silent_opt->value_or(false);

        if (ran->timed_out) {
            trace_.push_back("✗ shell [" + label + "] (timed out after " + std::to_string(ran->elapsed_ms) + "ms)");
            if (!ran->output.empty()) appendSection("shell [" + label + "]", ran->output);
            is_shell_fail = true;
            return std::unexpected("Shell command timed out");
        }
        if (ran->exit_code != 0 && !allow_fail) {
            trace_.push_back("✗ shell [" + label + "] (exit " + std::to_string(ran->exit_code) + ", " +
                             std::to_string(ran->elapsed_ms) + "ms)");
            if (!ran->output.empty()) appendSection("shell [" + label + "]", ran->output);
            is_shell_fail = true;
            return std::unexpected("Shell exited with code " + std::to_string(ran->exit_code));
        }

        std::string line = "✓ shell [" + label + "] (exit " + std::to_string(ran->exit_code);
        if (ran->exit_code != 0) line += ", allowed";
        line += ", " + std::to_string(ran->elapsed_ms) + "ms)";
        trace_.push_back(std::move(line));
        if (!silent && !ran->output.empty()) appendSection("shell [" + label + "]", ran->output);
        return {};
    }

    const CodeModeOptions& options_;
    WorkspaceRoots roots_;
    StagingLayer staging_;
    std::chrono::steady_clock::time_point started_at_;
    std::chrono::steady_clock::time_point deadline_;
    StringPairs blobs_;
    FileListMap named_files_;
    std::vector<std::string> trace_;
    std::vector<std::string> sections_;
};

constexpr std::string_view executeToolListJson() {
    return R"({"tools":[{"name":"execute","description":"Run a batch of workspace file and shell operations (read, edit, write, rm, glob, grep, shell) in a single turn with atomic multi-edit staging, rollback on failure, optional blobs map (no nested escaping), and compact 1-line-per-op trace output.","inputSchema":{"type":"object","required":["ops"],"properties":{"blobs":{"type":"object","description":"Optional map of named raw text strings referenced by old_blob, new_blob, or content_blob in ops to reuse snippets or keep ops concise."},"atomic":{"type":"boolean","description":"Stage edits/writes/deletes atomically and roll back all file mutations if any file op fails. Default true."},"rollback_on_shell_fail":{"type":"boolean","description":"Roll back committed file edits if a subsequent shell op exits non-zero. Default false."},"timeout_ms":{"type":"integer","description":"Overall batch timeout in milliseconds (default 120000, max 300000)."},"ops":{"type":"array","description":"Ordered operations to run sequentially. Stops on first error unless allow_fail is set on a shell op.","items":{"type":"object","required":["op"],"properties":{"op":{"type":"string","enum":["read","edit","write","rm","glob","grep","shell"]},"path":{"type":"string","description":"Workspace-relative or workspace-confined file/directory path."},"paths":{"type":"array","items":{"type":"string"},"description":"Multiple paths for read, edit, or rm."},"glob":{"type":"string","description":"Glob pattern (supports *, ?, **, [abc], {a,b}) for glob, grep filter, or multi-file read/edit/rm."},"files_from":{"type":"string","description":"Reuse the file list captured by an earlier glob, grep, or edit op via its 'as' field."},"as":{"type":"string","description":"Capture matched/modified file paths under this name for downstream files_from ops."},"start_line":{"type":"integer","description":"1-based start line for read."},"end_line":{"type":"integer","description":"1-based inclusive end line for read."},"old":{"type":"string","description":"Exact text to replace in edit."},"new":{"type":"string","description":"Replacement text in edit."},"old_blob":{"type":"string","description":"Key in blobs for edit old text."},"new_blob":{"type":"string","description":"Key in blobs for edit new text."},"replace_all":{"type":"boolean","description":"Replace every occurrence in edit. Default false."},"edits":{"type":"array","description":"Multiple sequential {old|old_blob, new|new_blob, replace_all?} edits applied to the same target.","items":{"type":"object","properties":{"old":{"type":"string"},"new":{"type":"string"},"old_blob":{"type":"string"},"new_blob":{"type":"string"},"replace_all":{"type":"boolean"}}}},"content":{"type":"string","description":"File text for write."},"content_blob":{"type":"string","description":"Key in blobs for write content."},"recursive":{"type":"boolean","description":"Allow recursive directory removal in rm. Default false."},"ignore_missing":{"type":"boolean","description":"Succeed when rm target does not exist. Default false."},"pattern":{"type":"string","description":"Glob pattern (for glob) or POSIX ERE / literal pattern (for grep)."},"fixed":{"type":"boolean","description":"Treat grep pattern as a literal substring instead of regex. Default false."},"case_insensitive":{"type":"boolean","description":"Case-insensitive matching for grep. Default false."},"max_matches":{"type":"integer","description":"Maximum grep matches to return (default 50, max 200)."},"command":{"type":"string","description":"Shell command executed via /bin/sh -c for shell op."},"cwd":{"type":"string","description":"Workspace-confined working directory for shell op."},"timeout_ms":{"type":"integer","description":"Per-command timeout in milliseconds for shell op (default 30000)."},"allow_fail":{"type":"boolean","description":"Do not abort the batch on non-zero shell exit. Default false."},"silent":{"type":"boolean","description":"Keep the 1-line trace entry but omit verbose output body for read/glob/grep/shell. Default false."}}}}}},"annotations":{"title":"Execute batch","destructiveHint":true,"openWorldHint":false}}]})";
}

void writeRpcResult(std::ostream& output, const std::string_view raw_id, const std::string_view result_json) {
    output << R"({"jsonrpc":"2.0","id":)" << raw_id << R"(,"result":)" << result_json << "}\n" << std::flush;
}

void writeRpcError(std::ostream& output, const std::string_view raw_id, const int code,
                   const std::string_view message) {
    std::string line = R"({"jsonrpc":"2.0","id":)";
    line += raw_id.empty() ? "null" : raw_id;
    line += R"(,"error":{"code":)" + std::to_string(code) + R"(,"message":)";
    json::appendJsonString(line, message);
    line += "}}\n";
    output << line << std::flush;
}

}  // namespace

std::expected<CodeMode, std::string> parseCodeMode(const std::string_view value, const std::string_view source) {
    const std::string lowered = toLowerAscii(value);
    if (lowered == "off" || lowered == "false" || lowered == "0" || lowered == "none") return CodeMode::Off;
    if (lowered == "soft" || lowered == "on" || lowered == "true" || lowered == "1" || lowered == "default") {
        return CodeMode::Soft;
    }
    if (lowered == "strict") return CodeMode::Strict;
    return std::unexpected(std::string(source) + ": unsupported codemode value '" + std::string(value) +
                           "' (expected one of: soft, strict, off)");
}

std::string_view codeModeName(const CodeMode mode) noexcept {
    switch (mode) {
        case CodeMode::Off: return "off";
        case CodeMode::Soft: return "soft";
        case CodeMode::Strict: return "strict";
    }
    return "off";
}

std::string_view codeModeInstructions(const CodeMode mode) noexcept {
    if (mode == CodeMode::Off) return {};
    if (mode == CodeMode::Strict) {
        return "Code Mode (strict) is enabled. Built-in file editing and shell tools are disabled; perform all file "
               "edits, file writes, deletions, batch reads/searches, and shell commands through the `execute` tool "
               "(server `codemode`). Batch related steps into one `ops` array (supporting `read`, `edit`, `write`, "
               "`rm`, `glob`, `grep`, `shell`, `as`/`files_from` chaining, and `blobs` for large/shared text). All "
               "file edits stage atomically and roll back if any edit fails.";
    }
    return "Code Mode is enabled via the `execute` tool (server `codemode`). Whenever a task involves 2 or more "
           "file reads, searches, edits, writes, deletions, or shell commands (e.g. multi-file edits, refactor + "
           "build/test, or reading several files), batch them into a single `execute` call instead of separate "
           "per-turn tool calls. `execute` supports `read`, `edit` (with `edits`, `replace_all`, or `glob`), "
           "`write`, `rm`, `glob`, `grep`, `shell`, `as`/`files_from` pipelines, and a top-level `blobs` map to "
           "avoid repeating large blocks. Contiguous edits/writes/deletes stage atomically and roll back on failure.";
}

std::string selfExecutablePath(const std::string_view argv0) {
    std::error_code ec;
#ifdef __linux__
    std::array<char, 4096> buf{};
    const ssize_t len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (len > 0) {
        std::string resolved(buf.data(), static_cast<std::size_t>(len));
        constexpr std::string_view deleted_suffix = " (deleted)";
        if (resolved.ends_with(deleted_suffix)) resolved.resize(resolved.size() - deleted_suffix.size());
        return resolved;
    }
#elifdef __APPLE__
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            const fs::path canonical = fs::weakly_canonical(buf.c_str(), ec);
            if (!ec) return canonical.string();
            return std::string(buf.c_str());
        }
    }
#endif
    if (!argv0.empty()) {
        const fs::path p(argv0);
        if (p.has_parent_path()) {
            const fs::path canonical = fs::weakly_canonical(p, ec);
            if (!ec) return canonical.string();
        }
        return std::string(argv0);
    }
    return "microgravity";
}

bool isCodeModeToolCall(const std::string_view title, const std::string_view raw_input) {
    const std::string lowered = toLowerAscii(title);
    const bool name_matches = lowered == "execute" || lowered.contains("codemode_execute") ||
                              lowered.contains("codemode/execute") || lowered.ends_with(" execute") ||
                              lowered.ends_with(" execute?");
    if (!raw_input.empty() && raw_input.front() == '{') {
        auto ops = json::findJsonMember(raw_input, "ops");
        if (ops && *ops && !(*ops)->empty() && (*ops)->front() == '[') {
            if (name_matches || lowered.empty() || lowered.contains("execute") || lowered.contains("codemode")) {
                return true;
            }
        }
    }
    return lowered.contains("codemode_execute") || lowered.contains("codemode/execute");
}

std::string summarizeCodeModeInput(const std::string_view raw_input) {
    if (raw_input.empty() || raw_input.front() != '{') return {};
    auto ops_member = json::findJsonMember(raw_input, "ops");
    if (!ops_member || !*ops_member || **ops_member == "null") return {};
    auto ops = json::jsonArrayElements(**ops_member);
    if (!ops || ops->empty()) return {};

    std::string summary = std::to_string(ops->size()) + (ops->size() == 1 ? " op: " : " ops: ");
    const std::size_t preview_limit = std::min<std::size_t>(ops->size(), 4);
    for (std::size_t idx = 0; idx < preview_limit; ++idx) {
        if (idx != 0) summary += ", ";
        const std::string_view entry = (*ops)[idx];
        auto op = json::nullableJsonStringMember(entry, "op");
        const std::string op_name = (op && *op) ? **op : std::string("op");
        summary += op_name;

        if (op_name == "shell") {
            if (auto cmd = json::nullableJsonStringMember(entry, "command"); cmd && *cmd && !(*cmd)->empty()) {
                summary += " [" + compactSingleLine(**cmd, 36) + "]";
            }
        } else if (auto path = json::nullableJsonStringMember(entry, "path"); path && *path && !(*path)->empty()) {
            summary += " " + compactSingleLine(**path, 28);
        } else if (auto pat = json::nullableJsonStringMember(entry, "pattern"); pat && *pat && !(*pat)->empty()) {
            summary += " " + compactSingleLine(**pat, 24);
        } else if (auto gl = json::nullableJsonStringMember(entry, "glob"); gl && *gl && !(*gl)->empty()) {
            summary += " " + compactSingleLine(**gl, 24);
        } else if (auto from = json::nullableJsonStringMember(entry, "files_from");
                   from && *from && !(*from)->empty()) {
            summary += " @" + compactSingleLine(**from, 20);
        }
    }
    if (ops->size() > preview_limit) {
        summary += ", +" + std::to_string(ops->size() - preview_limit) + " more";
    }
    return summary;
}

CodeModeResult executeCodeMode(const std::string_view arguments_json, const CodeModeOptions& options) {
    BatchRunner runner(options);
    return runner.run(arguments_json);
}

int runCodeModeMcpServer(const CodeModeOptions& options, std::istream& input, std::ostream& output) {
    (void)::signal(SIGPIPE, SIG_IGN);

    for (std::string line; std::getline(input, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;

        auto id_member = json::findJsonMember(line, "id");
        if (!id_member) {
            writeRpcError(output, "null", -32700, "Parse error: " + id_member.error());
            continue;
        }
        const bool has_id = id_member->has_value() && **id_member != "null";
        const std::string_view raw_id = has_id ? **id_member : std::string_view();

        auto method = json::nullableJsonStringMember(line, "method");
        if (!method) {
            if (has_id) writeRpcError(output, raw_id, -32600, "Invalid Request: " + method.error());
            continue;
        }
        if (!*method) {
            if (has_id) writeRpcError(output, raw_id, -32600, "Invalid Request: missing method");
            continue;
        }

        const std::string_view method_name = **method;
        if (!has_id) continue;

        auto params_member = json::findJsonMember(line, "params");
        const std::string_view params =
            (params_member && *params_member && **params_member != "null") ? **params_member : "{}";

        if (method_name == "initialize") {
            std::string version(mcp_default_protocol_version);
            if (auto requested = json::nullableJsonStringMember(params, "protocolVersion");
                requested && *requested && !(*requested)->empty()) {
                version = std::move(**requested);
            }
            std::string result = R"({"protocolVersion":)";
            json::appendJsonString(result, version);
            result += R"(,"capabilities":{"tools":{}},"serverInfo":{"name":"microgravity-codemode","version":)";
            json::appendJsonString(result, server_version);
            result += "}}";
            writeRpcResult(output, raw_id, result);
            continue;
        }

        if (method_name == "ping") {
            writeRpcResult(output, raw_id, "{}");
            continue;
        }

        if (method_name == "tools/list") {
            writeRpcResult(output, raw_id, executeToolListJson());
            continue;
        }

        if (method_name == "tools/call") {
            auto tool_name = json::nullableJsonStringMember(params, "name");
            if (!tool_name || !*tool_name) {
                writeRpcError(output, raw_id, -32602, "Invalid params: missing tool name");
                continue;
            }
            if (**tool_name != "execute") {
                writeRpcError(output, raw_id, -32602, "Unknown tool: " + **tool_name);
                continue;
            }
            auto args_member = json::findJsonMember(params, "arguments");
            if (!args_member) {
                writeRpcError(output, raw_id, -32602, "Invalid params: " + args_member.error());
                continue;
            }
            const std::string_view args_json = (*args_member && **args_member != "null") ? **args_member : "{}";

            const CodeModeResult ran = executeCodeMode(args_json, options);
            std::string result = R"({"content":[{"type":"text","text":)";
            json::appendJsonString(result, ran.text);
            result += ran.ok ? R"(}],"isError":false})" : R"(}],"isError":true})";
            writeRpcResult(output, raw_id, result);
            continue;
        }

        writeRpcError(output, raw_id, -32601, "Method not found: " + std::string(method_name));
    }
    return 0;
}

}  // namespace microgravity
