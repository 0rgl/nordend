#include "nordend/platform/dbus_loop.hpp"

#include <algorithm>
#include <poll.h>

#include "nordend/core/log.hpp"

namespace nordend::platform {

DbusLoop::DbusLoop(core::EventLoop& loop, dbus::Connection& connection, const char* name,
                   bool log_loss)
    : loop_{loop}, connection_{connection}, name_{name}, log_loss_{log_loss} {
    if (connection_.lost()) {
        lost_ = true;
        return;
    }
    connection_.set_lost_handler([this](dbus::Error error) { handle_lost(error); });
    sync();
}

DbusLoop::~DbusLoop() {
    *alive_ = false;
    connection_.set_lost_handler({});
    disarm();
}

void DbusLoop::sync() {
    if (lost_ || connection_.lost() || connection_.fd() < 0) {
        disarm();
        return;
    }

    const int current_fd = connection_.fd();
    auto want_mask = static_cast<unsigned>(POLLIN);
    if (connection_.wants_write()) {
        want_mask |= static_cast<unsigned>(POLLOUT);
    }
    const auto want = static_cast<short>(want_mask);

    if (current_fd != fd_ || want != events_ || fd_source_ == 0) {
        loop_.remove(fd_source_);
        fd_ = current_fd;
        events_ = want;
        fd_source_ = loop_.add_fd(fd_, events_, [this](short revents) { on_fd(revents); });
    }

    const std::optional<dbus::Connection::TimePoint> deadline = connection_.next_deadline();
    if (!deadline) {
        if (timeout_ != 0) {
            loop_.remove(timeout_);
            timeout_ = 0;
            scheduled_deadline_ = dbus::Connection::TimePoint::max();
        }
        return;
    }

    if (timeout_ == 0 || *deadline != scheduled_deadline_) {
        loop_.remove(timeout_);
        const auto remaining = *deadline - dbus::Connection::Clock::now();
        const auto delay = std::max(std::chrono::milliseconds{0},
                                    std::chrono::ceil<std::chrono::milliseconds>(remaining));
        scheduled_deadline_ = *deadline;
        timeout_ = loop_.add_timer(delay, std::chrono::milliseconds{0}, [this] { on_timer(); });
    }
}

void DbusLoop::on_fd(short revents) {
    if (lost_) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;
    const auto mask = static_cast<unsigned>(revents);

    if ((mask & static_cast<unsigned>(POLLOUT)) != 0U) {
        connection_.on_writable();
        if (!*alive || lost_) {
            return;
        }
    }

    const unsigned read_mask = static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                               static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLNVAL);
    if ((mask & read_mask) != 0U) {
        connection_.on_readable();
        if (!*alive || lost_) {
            return;
        }
    }

    sync();
}

void DbusLoop::on_timer() {
    if (lost_) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;
    timeout_ = 0;
    scheduled_deadline_ = dbus::Connection::TimePoint::max();
    connection_.on_timeout();
    if (!*alive || lost_) {
        return;
    }
    sync();
}

void DbusLoop::handle_lost(dbus::Error error) {
    if (lost_) {
        return;
    }
    lost_ = true;
    if (log_loss_) {
        log::info("{}: the bus went away ({}); no longer following it", name_, error.reason);
    }
    disarm();
    if (lost_handler_) {
        std::function<void()> handler = std::move(lost_handler_);
        handler();
    }
}

void DbusLoop::disarm() {
    loop_.remove(fd_source_);
    loop_.remove(timeout_);
    fd_source_ = 0;
    timeout_ = 0;
    fd_ = -1;
    events_ = 0;
    scheduled_deadline_ = dbus::Connection::TimePoint::max();
}

}  // namespace nordend::platform
