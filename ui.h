// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <expected>
#include <string>

#include "api.h"
#include "slash-command.h"

namespace microgravity {

// Run one interactive terminal session. Owns the terminal until the user quits
// and restores it before returning.
std::expected<void, std::string> runInteractive(GravityApiConfig config, const SlashCommandRegistry& commands);

}  // namespace microgravity
