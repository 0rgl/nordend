#include "nordend/platform/notifier.hpp"

#include <expected>
#include <string_view>

#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform {
namespace {

void add_hint(dbus::Writer& body, std::string_view name, std::string_view value) {
    static_cast<void>(body.open_dict_entry());
    static_cast<void>(body.string(name));
    static_cast<void>(body.open_variant("s"));
    static_cast<void>(body.string(value));
    static_cast<void>(body.close());
    static_cast<void>(body.close());
}

}  // namespace

bool Notifier::connect() {
    if (connected()) {
        return true;
    }
    close();
    const auto address = address_ ? *address_ : dbus::session_bus_address();
    if (!address) {
        log::debug("notification: {}", address.error().reason);
        return false;
    }
    auto connection = dbus::Connection::connect(*address);
    if (!connection) {
        log::debug("notification: {}", connection.error().reason);
        return false;
    }
    connection_ = std::move(*connection);
    bus_ = std::make_unique<DbusLoop>(loop_, *connection_, "notification", /*log_loss=*/false);
    return true;
}

void Notifier::show(const Notification& notification) {
    if (!connect()) {
        return;
    }
    dbus::Writer body;
    static_cast<void>(body.string("Nordend"));
    static_cast<void>(body.uint32(0));  // replaces none
    static_cast<void>(body.string("nordend"));
    static_cast<void>(body.string(notification.summary));
    static_cast<void>(body.string(notification.body));
    static_cast<void>(body.open_array("s"));  // no actions
    static_cast<void>(body.close());
    static_cast<void>(body.open_array("{sv}"));
    add_hint(body, "desktop-entry", "nordend");
    add_hint(body, "category", notification.error ? "transfer.error" : "transfer.complete");
    static_cast<void>(body.close());
    static_cast<void>(body.int32(-1));  // shown for as long as the server likes
    const auto sent = connection_->call(
        {.destination = "org.freedesktop.Notifications",
         .path = "/org/freedesktop/Notifications",
         .interface = "org.freedesktop.Notifications",
         .member = "Notify"},
        body, [this](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
            --unanswered_;
            if (!reply) {
                log::debug("notification: {} {}", reply.error().name, reply.error().message);
            }
        });
    if (!sent) {
        log::debug("notification: {}", sent.error().reason);
        return;
    }
    ++unanswered_;
    bus_->sync();
}

void Notifier::finish(std::chrono::milliseconds timeout) {
    if (unanswered_ > 0 && connected() &&
        !dbus::run_until(
            *connection_, [this] { return unanswered_ == 0; },
            dbus::Connection::Clock::now() + timeout)) {
        log::debug("notification: no answer before the end");
    }
    close();
}

void Notifier::close() {
    bus_.reset();
    connection_.reset();
    unanswered_ = 0;
}

}  // namespace nordend::platform
