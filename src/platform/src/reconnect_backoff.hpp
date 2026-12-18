#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/log.hpp"

namespace nordend::platform {

// Exponential backoff and retry-timer state for reconnecting to the system bus
// (initial, 2*initial, ..., max). Resets back to initial only after a connection stays up for at
// least max_delay, so repeated forced disconnects cannot spin a tight reconnect loop.
class ReconnectBackoff {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    ReconnectBackoff(const char* name, std::chrono::milliseconds initial,
                     std::chrono::milliseconds max_delay) noexcept
        : name_{name},
          initial_{std::max(initial, std::chrono::milliseconds{1})},
          max_{std::max(max_delay, initial_)},
          next_{initial_} {}

    [[nodiscard]] std::chrono::milliseconds next_delay(TimePoint now = Clock::now()) noexcept {
        if (connected_) {
            connected_ = false;
            if (now - connected_since_ >= max_) {
                next_ = initial_;
            }
        }
        const std::chrono::milliseconds delay = next_;
        next_ = next_ >= max_ - next_ ? max_ : next_ * 2;
        return delay;
    }

    void note_ready(TimePoint now = Clock::now()) {
        connected_since_ = now;
        connected_ = true;
        if (!reconnecting_) {
            return;
        }
        const std::size_t attempts = attempts_;
        reconnecting_ = false;
        attempts_ = 0;
        failure_logged_ = false;
        log::info("{}: system bus reconnected after {} {}", name_, attempts,
                  attempts == 1 ? "attempt" : "attempts");
    }

    void note_lost(std::string_view reason) {
        if (!reconnecting_) {
            reconnecting_ = true;
            attempts_ = 0;
            failure_logged_ = false;
            log::info("{}: system bus lost ({}); reconnecting", name_, reason);
            return;
        }
        note_attempt_failed(reason);
    }

    void note_attempt_failed(std::string_view reason) {
        if (!failure_logged_) {
            failure_logged_ = true;
            log::info("{}: reconnect failed ({}); retrying", name_, reason);
        }
    }

    void schedule(core::EventLoop& loop, const std::shared_ptr<bool>& guard,
                  std::function<void()> attempt) {
        if (timer_ != 0) {
            return;
        }
        timer_ = loop.add_timer(next_delay(), std::chrono::milliseconds{0},
                                [this, guard, fn = std::move(attempt)] {
                                    if (!*guard) {
                                        return;
                                    }
                                    timer_ = 0;
                                    ++attempts_;
                                    fn();
                                });
    }

    void cancel(core::EventLoop& loop) {
        loop.remove(timer_);
        timer_ = 0;
        reconnecting_ = false;
    }

private:
    const char* name_;
    std::chrono::milliseconds initial_;
    std::chrono::milliseconds max_;
    std::chrono::milliseconds next_;
    TimePoint connected_since_;
    bool connected_{false};
    bool reconnecting_{false};
    bool failure_logged_{false};
    std::size_t attempts_{0};
    core::EventLoop::SourceId timer_{0};
};

}  // namespace nordend::platform
