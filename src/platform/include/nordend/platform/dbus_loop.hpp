#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/connection.hpp"

namespace nordend::platform {

// Drives a dbus::Connection from EventLoop: watches its socket for POLLIN (and POLLOUT while
// connecting or flushing queued writes) and maintains one timer for its earliest deadline.
//
// When the connection goes away (EOF, socket error, protocol error, handshake timeout), it stops
// watching the socket and logs the reason once; the event loop carries on.
//
// Loop thread only. Must not outlive the loop or the connection.
class DbusLoop {
public:
    DbusLoop(core::EventLoop& loop, dbus::Connection& connection, const char* name,
             bool log_loss = true);
    ~DbusLoop();

    DbusLoop(const DbusLoop&) = delete;
    DbusLoop& operator=(const DbusLoop&) = delete;
    DbusLoop(DbusLoop&&) = delete;
    DbusLoop& operator=(DbusLoop&&) = delete;

    // Updates the fd watch (POLLIN / POLLOUT) and timeout timer for the connection's current
    // state. Call after queuing a call, send, or match from outside a connection callback.
    void sync();

    [[nodiscard]] bool lost() const noexcept { return lost_; }

    // Called once when the connection goes away.
    void set_lost_handler(std::function<void()> lost) { lost_handler_ = std::move(lost); }

private:
    void on_fd(short revents);
    void on_timer();
    void handle_lost(dbus::Error error);
    void disarm();

    core::EventLoop& loop_;
    dbus::Connection& connection_;
    const char* name_;
    int fd_{-1};
    short events_{0};
    core::EventLoop::SourceId fd_source_{0};
    core::EventLoop::SourceId timeout_{0};
    dbus::Connection::TimePoint scheduled_deadline_{dbus::Connection::TimePoint::max()};
    bool lost_{false};
    bool log_loss_{true};
    std::function<void()> lost_handler_;
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform
