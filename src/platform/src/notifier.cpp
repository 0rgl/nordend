#include "nordend/platform/notifier.hpp"

#include <algorithm>
#include <expected>
#include <optional>
#include <string_view>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kNotificationsService = "org.freedesktop.Notifications";
constexpr std::string_view kNotificationsPath = "/org/freedesktop/Notifications";
constexpr std::string_view kNotificationsInterface = "org.freedesktop.Notifications";
constexpr std::size_t kMaxActivationTokenBytes = 1024;

struct IdText {
    std::uint32_t id{0};
    std::string_view text;
};

std::optional<IdText> read_id_and_text(const dbus::ReceivedMessage& message) {
    if (message.header().signature != "us") {
        return std::nullopt;
    }
    dbus::Reader reader = message.reader();
    const auto id = reader.uint32();
    const auto text = reader.string();
    if (!id || !text || !reader.finish()) {
        return std::nullopt;
    }
    return IdText{.id = *id, .text = *text};
}

bool is_valid_token(std::string_view token) noexcept {
    if (token.empty() || token.size() > kMaxActivationTokenBytes) {
        return false;
    }
    return std::ranges::all_of(token, [](char ch) noexcept {
        const auto uch = static_cast<unsigned char>(ch);
        return uch >= 0x20U && uch != 0x7FU;
    });
}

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

void Notifier::subscribe() {
    subscribed_ = true;
    auto watch = [this](std::string_view member,
                        void (Notifier::*handler)(const dbus::ReceivedMessage&)) {
        dbus::MatchRule rule;
        rule.sender = std::string{kNotificationsService};
        rule.path = std::string{kNotificationsPath};
        rule.interface = std::string{kNotificationsInterface};
        rule.member = std::string{member};
        const auto added = connection_->add_match(
            std::move(rule),
            [this, handler](const dbus::ReceivedMessage& message) { (this->*handler)(message); });
        if (!added) {
            log::debug("notification: {}", added.error().reason);
        }
    };

    watch("ActivationToken", &Notifier::on_activation_token);
    watch("ActionInvoked", &Notifier::on_action_invoked);
    watch("NotificationClosed", &Notifier::on_notification_closed);
}

void Notifier::cancel_close_timer() {
    if (close_timer_ != 0) {
        loop_.remove(close_timer_);
        close_timer_ = 0;
    }
}

void Notifier::on_activation_token(const dbus::ReceivedMessage& message) {
    if (closing_) {
        return;
    }
    const auto parsed = read_id_and_text(message);
    if (!parsed) {
        return;
    }
    const auto it = active_.find(parsed->id);
    if (it == active_.end() || it->second.server != message.header().sender) {
        return;
    }
    if (is_valid_token(parsed->text)) {
        it->second.activation_token.assign(parsed->text);
    } else {
        it->second.activation_token.clear();
    }
}

void Notifier::on_action_invoked(const dbus::ReceivedMessage& message) {
    if (closing_) {
        return;
    }
    const auto parsed = read_id_and_text(message);
    if (!parsed || parsed->text != "default") {
        return;
    }
    const auto it = active_.find(parsed->id);
    if (it == active_.end() || it->second.server != message.header().sender ||
        !it->second.on_click) {
        return;
    }
    const std::string token = std::exchange(it->second.activation_token, {});
    const ClickHandler on_click = it->second.on_click;
    on_click(token);
}

void Notifier::on_notification_closed(const dbus::ReceivedMessage& message) {
    if (message.header().signature != "uu") {
        return;
    }
    dbus::Reader reader = message.reader();
    const auto id = reader.uint32();
    const auto reason = reader.uint32();
    if (!id || !reason || !reader.finish()) {
        return;
    }
    const auto it = active_.find(*id);
    if (it != active_.end() && it->second.server == message.header().sender) {
        active_.erase(it);
    }
}

void Notifier::show(const Notification& notification, ClickHandler on_click) {
    cancel_close_timer();
    if (!connect()) {
        return;
    }
    const bool clickable = static_cast<bool>(on_click);
    if (clickable && !subscribed_) {
        subscribe();
    }
    dbus::Writer body;
    static_cast<void>(body.string("Nordend"));
    static_cast<void>(body.uint32(0));  // replaces none
    static_cast<void>(body.string("nordend"));
    static_cast<void>(body.string(notification.summary));
    static_cast<void>(body.string(notification.body));
    static_cast<void>(body.open_array("s"));
    if (clickable) {
        static_cast<void>(body.string("default"));
        static_cast<void>(body.string(core::tr("Show")));
    }
    static_cast<void>(body.close());
    static_cast<void>(body.open_array("{sv}"));
    add_hint(body, "desktop-entry", "nordend");
    add_hint(body, "category", notification.error ? "transfer.error" : "transfer.complete");
    static_cast<void>(body.close());
    static_cast<void>(body.int32(-1));  // shown for as long as the server likes
    const auto sent = connection_->call(
        {.destination = kNotificationsService,
         .path = kNotificationsPath,
         .interface = kNotificationsInterface,
         .member = "Notify"},
        body,
        [this, on_click = std::move(on_click)](
            std::expected<dbus::ReceivedMessage, dbus::CallError> reply) mutable {
            --unanswered_;
            if (!reply) {
                log::debug("notification: {} {}", reply.error().name, reply.error().message);
                return;
            }
            if (closing_ || !on_click || reply->header().signature != "u") {
                return;
            }
            dbus::Reader reader = reply->reader();
            const auto id = reader.uint32();
            if (!id || !reader.finish() || *id == 0) {
                return;
            }
            const std::string_view sender = reply->header().sender;
            if (sender.empty()) {
                return;
            }
            active_.insert_or_assign(*id, ActiveNotification{.server = std::string{sender},
                                                             .on_click = std::move(on_click),
                                                             .activation_token = {}});
        });
    if (!sent) {
        log::debug("notification: {}", sent.error().reason);
        return;
    }
    ++unanswered_;
    bus_->sync();
}

void Notifier::close_after(std::chrono::milliseconds delay) {
    if (!connected()) {
        return;
    }
    cancel_close_timer();
    if (delay <= std::chrono::milliseconds{0}) {
        close();
        return;
    }
    close_timer_ = loop_.add_timer(delay, std::chrono::milliseconds{0}, [this] {
        close_timer_ = 0;
        close();
    });
}

void Notifier::finish(std::chrono::milliseconds timeout) {
    cancel_close_timer();
    closing_ = true;
    active_.clear();
    if (unanswered_ > 0 && connected() &&
        !dbus::run_until(
            *connection_, [this] { return unanswered_ == 0; },
            dbus::Connection::Clock::now() + timeout)) {
        log::debug("notification: no answer before the end");
    }
    close();
}

void Notifier::close() {
    cancel_close_timer();
    bus_.reset();
    connection_.reset();
    unanswered_ = 0;
    subscribed_ = false;
    closing_ = false;
    active_.clear();
}

}  // namespace nordend::platform
