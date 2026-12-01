// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "event-emitter.h"

#include <mutex>
#include <utility>

namespace microgravity {

GravityEventEmitter::GravityEventEmitter(GravityEventHandler handler) : handler_(std::move(handler)) {}

void GravityEventEmitter::setHandler(GravityEventHandler handler) {
    const std::lock_guard lock(mutex_);
    handler_ = std::move(handler);
}

void GravityEventEmitter::clearHandler() {
    const std::lock_guard lock(mutex_);
    handler_ = {};
}

void GravityEventEmitter::emit(const GravityEvent& event) const noexcept {
    try {
        GravityEventHandler handler;
        {
            const std::lock_guard lock(mutex_);
            handler = handler_;
        }
        if (!handler) {
            return;
        }

        // Invoke outside the mutex so handlers can call back into GravityApi
        // (such as interrupt()) without deadlocking.
        handler(event);
        // Presentation code must not corrupt session state by throwing.
        // NOLINTNEXTLINE(bugprone-empty-catch): handler failures are deliberately dropped.
    } catch (...) {}
}

}  // namespace microgravity
