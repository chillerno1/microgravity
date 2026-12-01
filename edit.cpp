// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "edit.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

std::vector<std::string_view> splitLines(const std::string_view text) {
    std::vector<std::string_view> lines;
    for (std::size_t begin = 0; begin < text.size();) {
        const std::size_t newline = text.find('\n', begin);
        const std::size_t text_end = newline == std::string_view::npos ? text.size() : newline;
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline + 1;
        std::string_view line = text.substr(begin, text_end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        begin = end;
    }
    return lines;
}

}  // namespace

namespace microgravity {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): old_text precedes new_text as in every diff API.
EditResult diffEditResult(std::string path, const std::string_view old_text, const std::string_view new_text) {
    EditResult result{.path = std::move(path), .hunks = {}};
    if (old_text == new_text) {
        return result;
    }

    const std::vector<std::string_view> old_lines = splitLines(old_text);
    const std::vector<std::string_view> new_lines = splitLines(new_text);

    std::size_t prefix = 0;
    const std::size_t shared_limit = std::min(old_lines.size(), new_lines.size());
    while (prefix < shared_limit && old_lines[prefix] == new_lines[prefix]) {
        ++prefix;
    }

    std::size_t suffix = 0;
    const std::size_t remaining_limit = shared_limit - prefix;
    while (suffix < remaining_limit &&
           old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix]) {
        ++suffix;
    }

    const std::size_t old_end = old_lines.size() - suffix;
    const std::size_t new_end = new_lines.size() - suffix;

    EditHunk hunk{
        .old_start = prefix + 1,
        .new_start = prefix + 1,
        .context_before = prefix == 0 ? std::nullopt : std::optional<std::string>(new_lines[prefix - 1]),
        .removed_lines = {},
        .added_lines = {},
        .context_after = new_end < new_lines.size() ? std::optional<std::string>(new_lines[new_end]) : std::nullopt,
    };
    for (std::size_t index = prefix; index < old_end; ++index) {
        hunk.removed_lines.emplace_back(old_lines[index]);
    }
    for (std::size_t index = prefix; index < new_end; ++index) {
        hunk.added_lines.emplace_back(new_lines[index]);
    }
    result.hunks.push_back(std::move(hunk));
    return result;
}

}  // namespace microgravity
