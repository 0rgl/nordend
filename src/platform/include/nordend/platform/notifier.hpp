#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus_loop.hpp"

namespace nordend::platform {

struct Notification {
    std::string summary;
    // Servers may read markup in it: nothing that comes from file names.
    std::string body;
    bool error{false};
};

// Shows desktop notifications (org.freedesktop.Notifications.Notify). Connects to the session bus
// for the first one and stays connected until close(): GNOME Shell takes a notification away once
// its sender leaves the bus. Without a notification server nothing happens.
//
// Loop thread only. Must not outlive the loop.
class Notifier {
public:
    explicit Notifier(core::EventLoop& loop) : loop_{loop} {}

    // Uses an explicit bus (for tests on a private dbus-daemon).
    Notifier(core::EventLoop& loop, dbus::Address bus_address)
        : loop_{loop}, address_{std::move(bus_address)} {}

    ~Notifier() { close(); }

    Notifier(const Notifier&) = delete;
    Notifier& operator=(const Notifier&) = delete;
    Notifier(Notifier&&) = delete;
    Notifier& operator=(Notifier&&) = delete;

    void show(const Notification& notification);

    // Leaves the bus: the notifications have been seen.
    void close();

    // Waits, for timeout at most, until the server has what was shown. Only once the loop has
    // ended.
    void finish(std::chrono::milliseconds timeout);

    [[nodiscard]] bool connected() const noexcept { return connection_ && !connection_->lost(); }

private:
    [[nodiscard]] bool connect();

    core::EventLoop& loop_;
    std::optional<dbus::Address> address_;
    std::unique_ptr<dbus::Connection> connection_;
    std::unique_ptr<DbusLoop> bus_;
    std::size_t unanswered_{0};
};

}  // namespace nordend::platform
