#include "nordend/platform/sleep_inhibitor.hpp"

#include <cstdint>
#include <string_view>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform {

SleepInhibitor::~SleepInhibitor() {
    *alive_ = false;
    loop_.remove(timer_);
    disconnect();
}

void SleepInhibitor::set_active(bool active) {
    if (active_ == active) {
        return;
    }
    active_ = active;
    if (active) {
        timer_ = loop_.add_timer(delay_, std::chrono::milliseconds{0}, [this] {
            timer_ = 0;
            request();
        });
        return;
    }
    loop_.remove(timer_);
    timer_ = 0;
    disconnect();  // an answer still on its way is dropped with its descriptor
    lock_.reset();
}

void SleepInhibitor::request() {
    const auto address = address_ ? *address_ : dbus::system_bus_address();
    if (!address) {
        log::debug("sleep lock: {}", address.error().reason);
        return;
    }
    dbus::ConnectionOptions options;
    options.handshake_timeout = timeout_;
    auto connection = dbus::Connection::connect(*address, options);
    if (!connection) {
        log::debug("sleep lock: {}", connection.error().reason);
        return;
    }
    connection_ = std::move(*connection);

    dbus::Writer body;
    static_cast<void>(body.string("sleep"));
    static_cast<void>(body.string("Nordend"));
    static_cast<void>(body.string(core::tr("Working on files")));
    static_cast<void>(body.string("block"));
    const auto sent = connection_->call(
        {.destination = "org.freedesktop.login1",
         .path = "/org/freedesktop/login1",
         .interface = "org.freedesktop.login1.Manager",
         .member = "Inhibit",
         .flags = dbus::kNoAutoStart,
         .timeout = timeout_},
        body, [this](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
            take(std::move(reply));
        });
    if (!sent) {
        log::debug("sleep lock: {}", sent.error().reason);
        connection_.reset();
        return;
    }
    bus_ = std::make_unique<DbusLoop>(loop_, *connection_, "sleep lock", /*log_loss=*/false);
}

void SleepInhibitor::take(std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
    if (!reply) {
        log::debug("sleep lock: {} {}", reply.error().name, reply.error().message);
    } else if (const auto index = reply->reader().unix_fd(); index && *index < reply->fds.size()) {
        lock_ = std::move(reply->fds.at(*index));
    }
    // Not from inside the connection's own callback.
    loop_.post([this, alive = alive_, answered = connection_.get()] {
        if (*alive && connection_.get() == answered) {
            disconnect();
        }
    });
}

void SleepInhibitor::disconnect() {
    bus_.reset();
    connection_.reset();
}

}  // namespace nordend::platform
