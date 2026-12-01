// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace microgravity {

enum class CodeMode : std::uint8_t {
    Off,
    Soft,
    Strict,
};

std::expected<CodeMode, std::string> parseCodeMode(std::string_view value, std::string_view source);
std::string_view codeModeName(CodeMode mode) noexcept;

// Concise usage guidance appended to Antigravity's system prompt when Code Mode is active.
std::string_view codeModeInstructions(CodeMode mode) noexcept;

// Resolves the canonical path to the running microgravity binary so ACP can spawn
// `microgravity mcp-codemode` as a stdio MCP server.
std::string selfExecutablePath(std::string_view argv0 = {});

// Recognizes ACP/MCP tool calls targeting the built-in codemode execute tool.
bool isCodeModeToolCall(std::string_view title, std::string_view raw_input);

// Produces a compact single-line overview of a Code Mode execute request for the
// TUI header, saved transcript, and interactive permission modal.
std::string summarizeCodeModeInput(std::string_view raw_input);

struct CodeModeOptions {
    std::filesystem::path root;
    std::vector<std::filesystem::path> additional_roots;
    std::size_t max_ops = 64;
    long default_shell_timeout_ms = 30000;
    long max_batch_timeout_ms = 120000;
    std::size_t max_output_bytes = std::size_t{64} * 1024;
    std::size_t max_file_bytes = std::size_t{2} * 1024 * 1024;
    std::size_t max_staged_bytes = std::size_t{16} * 1024 * 1024;
};

struct CodeModeResult {
    bool ok = true;
    std::string text;
};

// Executes one Code Mode `execute` batch (JSON arguments object with `ops` and optional `blobs`).
CodeModeResult executeCodeMode(std::string_view arguments_json, const CodeModeOptions& options);

// Runs the stdio JSON-RPC 2.0 MCP server exposing the single eager `execute` tool.
int runCodeModeMcpServer(const CodeModeOptions& options, std::istream& input, std::ostream& output);

}  // namespace microgravity
