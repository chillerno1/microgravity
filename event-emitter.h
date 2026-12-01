// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "edit.h"

namespace microgravity {

enum class GravityEventType : std::uint8_t {
    TurnStarted,
    ThoughtDelta,
    TextDelta,
    ToolStarted,
    ToolFinished,
    TurnCompleted,
    TurnInterrupted,
    Error,
};

// Events are intentionally plain data so a UI or serve front end can copy
// them into its own queue without depending on GravityApi internals.
struct GravityEvent {
    GravityEventType type;
    std::string turn_id;
    std::string call_id;
    std::string tool_name;
    std::string text;
    std::shared_ptr<const EditResult> edit;
    bool succeeded = true;
};

using GravityEventHandler = std::function<void(const GravityEvent&)>;

// One-way boundary from GravityApi to its consumer. Commands and cancellation
// travel in the opposite direction through explicit GravityApi methods.
class GravityEventEmitter {
public:
    GravityEventEmitter() = default;
    explicit GravityEventEmitter(GravityEventHandler handler);

    ~GravityEventEmitter() = default;
    GravityEventEmitter(const GravityEventEmitter&) = delete;
    GravityEventEmitter& operator=(const GravityEventEmitter&) = delete;
    GravityEventEmitter(GravityEventEmitter&&) = delete;
    GravityEventEmitter& operator=(GravityEventEmitter&&) = delete;

    void setHandler(GravityEventHandler handler);
    void clearHandler();
    void emit(const GravityEvent& event) const noexcept;

private:
    mutable std::mutex mutex_;
    GravityEventHandler handler_;
};

}  // namespace microgravity
