#pragma once

#include <chrono>
#include <expected>
#include <memory>
#include <optional>
#include <utility>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus_loop.hpp"

namespace nordend::platform {

// Keeps the system from sleeping while files are being worked on, with a logind sleep lock
// (org.freedesktop.login1.Manager.Inhibit). Asks for it only after kDelay of work, so short
// operations never reach the bus, and is connected only until the answer. Without logind, or when
// it refuses or does not answer, nothing is held.
//
// Loop thread only. Must not outlive the loop.
class SleepInhibitor {
public:
    static constexpr std::chrono::milliseconds kDelay{std::chrono::seconds{2}};
    static constexpr std::chrono::milliseconds kTimeout{std::chrono::seconds{10}};

    explicit SleepInhibitor(core::EventLoop& loop) : loop_{loop} {}

    // Uses an explicit bus (for tests on a private dbus-daemon).
    SleepInhibitor(core::EventLoop& loop, dbus::Address bus_address,
                   std::chrono::milliseconds delay, std::chrono::milliseconds timeout)
        : loop_{loop}, address_{std::move(bus_address)}, delay_{delay}, timeout_{timeout} {}

    ~SleepInhibitor();

    SleepInhibitor(const SleepInhibitor&) = delete;
    SleepInhibitor& operator=(const SleepInhibitor&) = delete;
    SleepInhibitor(SleepInhibitor&&) = delete;
    SleepInhibitor& operator=(SleepInhibitor&&) = delete;

    // false releases the lock at once.
    void set_active(bool active);

    [[nodiscard]] bool held() const noexcept { return lock_.valid(); }

    [[nodiscard]] bool connected() const noexcept { return connection_ != nullptr; }

private:
    void request();
    void take(std::expected<dbus::ReceivedMessage, dbus::CallError> reply);
    void disconnect();

    core::EventLoop& loop_;
    std::optional<dbus::Address> address_;
    std::chrono::milliseconds delay_{kDelay};
    std::chrono::milliseconds timeout_{kTimeout};
    bool active_{false};
    core::EventLoop::SourceId timer_{0};
    std::unique_ptr<dbus::Connection> connection_;
    std::unique_ptr<DbusLoop> bus_;
    dbus::UniqueFd lock_;
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform
