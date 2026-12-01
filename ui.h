// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <string>

#include "api.h"
#include "slash-command.h"

namespace microgravity {

struct UiOptions {
    bool start_swarm = false;
    std::size_t max_workers = 4;
    std::optional<std::string> initial_prompt;
};

// Run one interactive terminal session. Owns the terminal until the user quits
// and restores it before returning.
std::expected<void, std::string> runInteractive(GravityApiConfig config, const SlashCommandRegistry& commands,
                                                const UiOptions& options = {});

}  // namespace microgravity
