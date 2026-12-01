// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace microgravity {

struct ToolCallRecord {
    std::string call_id;
    std::string name;
    std::string arguments;
};

struct ToolOutputRecord {
    std::string call_id;
    std::string output;
};

struct ResponseMessage {
    std::string role;
    std::string text;
};

std::string userMessageItem(std::string_view message);
std::string assistantMessageItem(std::string_view message);
std::string toolCallItem(const ToolCallRecord& call);
std::string toolOutputItem(const ToolOutputRecord& output);

std::expected<std::string, std::string> responseItemType(std::string_view item);
std::expected<std::optional<ResponseMessage>, std::string> responseMessage(std::string_view item);
std::expected<std::optional<ToolCallRecord>, std::string> responseToolCall(std::string_view item);
std::expected<std::optional<ToolOutputRecord>, std::string> responseToolOutput(std::string_view item);

}  // namespace microgravity
