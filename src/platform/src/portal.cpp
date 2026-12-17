#include "nordend/platform/portal.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kService = "org.freedesktop.portal.Desktop";
constexpr std::string_view kPath = "/org/freedesktop/portal/desktop";
constexpr std::string_view kSettings = "org.freedesktop.portal.Settings";
constexpr std::string_view kNamespace = "org.freedesktop.appearance";
// How long the start waits for the portal: it may still be starting (D-Bus activation). Past
// this, the answer comes later through DbusLoop and the colours change then.
constexpr std::chrono::milliseconds kStartWait{300};

std::expected<void, dbus::Error> read_rgb_struct(dbus::Reader& reader, std::array<double, 3>& rgb) {
    if (const auto entered = reader.enter_struct(); !entered) {
        return std::unexpected(entered.error());
    }
    const auto r = reader.float64();
    if (!r) {
        return std::unexpected(r.error());
    }
    const auto g = reader.float64();
    if (!g) {
        return std::unexpected(g.error());
    }
    const auto b = reader.float64();
    if (!b) {
        return std::unexpected(b.error());
    }
    if (const auto left = reader.leave(); !left) {
        return std::unexpected(left.error());
    }
    rgb = {*r, *g, *b};
    return {};
}

bool is_no_portal_error(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name.ends_with(".ServiceUnknown") || error.name.ends_with(".NameHasNoOwner") ||
            error.name.ends_with(".UnknownMethod") || error.name.ends_with(".UnknownInterface"));
}

std::string error_text(const dbus::CallError& error) {
    if (!error.message.empty()) {
        return error.message;
    }
    if (!error.name.empty()) {
        return error.name;
    }
    if (error.kind == dbus::CallErrorKind::timeout) {
        return "call timed out";
    }
    if (error.kind == dbus::CallErrorKind::disconnected) {
        return "connection lost";
    }
    return "D-Bus error";
}

}  // namespace

Appearance appearance_from(std::optional<std::uint32_t> color_scheme,
                           std::optional<std::array<double, 3>> accent) {
    Appearance appearance;
    appearance.dark = color_scheme == 1;
    if (accent && std::ranges::all_of(*accent, [](double v) { return v >= 0.0 && v <= 1.0; })) {
        appearance.accent = accent;
    }
    return appearance;
}

std::expected<PortalAppearanceData, dbus::Error> parse_portal_read_all(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "a{sa{sv}}") {
        return std::unexpected(dbus::Error{"unexpected ReadAll signature"});
    }
    dbus::Reader reader = message.reader(limits);
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }

    PortalAppearanceData result;
    while (!reader.at_end()) {
        if (const auto entry = reader.enter_dict_entry(); !entry) {
            return std::unexpected(entry.error());
        }
        const auto space = reader.string();
        if (!space) {
            return std::unexpected(space.error());
        }
        if (*space == kNamespace) {
            const auto ok = dbus::read_properties(
                reader,
                [&result](std::string_view key,
                          dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
                    if (key == "color-scheme") {
                        std::uint32_t scheme = 0;
                        const auto matched = value.read_uint32(scheme);
                        if (!matched) {
                            return std::unexpected(matched.error());
                        }
                        if (*matched) {
                            result.has_color_scheme = true;
                            result.color_scheme = scheme;
                        }
                    } else if (key == "accent-color") {
                        std::array<double, 3> rgb{};
                        const auto matched = value.read_as(
                            "(ddd)", [&rgb](dbus::Reader& r) { return read_rgb_struct(r, rgb); });
                        if (!matched) {
                            return std::unexpected(matched.error());
                        }
                        if (*matched) {
                            result.has_accent_color = true;
                            result.accent_color = rgb;
                        }
                    }
                    return {};
                });
            if (!ok) {
                return std::unexpected(ok.error());
            }
        } else if (const auto skipped = reader.skip(); !skipped) {
            return std::unexpected(skipped.error());
        }
        if (const auto left = reader.leave(); !left) {
            return std::unexpected(left.error());
        }
    }

    if (const auto left = reader.leave(); !left) {
        return std::unexpected(left.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return result;
}

std::expected<PortalSettingChange, dbus::Error> parse_portal_setting_changed(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "ssv") {
        return std::unexpected(dbus::Error{"unexpected SettingChanged signature"});
    }
    dbus::Reader reader = message.reader(limits);
    const auto space = reader.string();
    if (!space) {
        return std::unexpected(space.error());
    }
    const auto key = reader.string();
    if (!key) {
        return std::unexpected(key.error());
    }

    PortalSettingChange change;
    const auto val = dbus::read_variant(
        reader, [&](dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (*space != kNamespace) {
                return {};
            }
            if (*key == "color-scheme") {
                std::uint32_t scheme = 0;
                const auto matched = value.read_uint32(scheme);
                if (!matched) {
                    return std::unexpected(matched.error());
                }
                if (*matched) {
                    change.kind = PortalSettingKind::color_scheme;
                    change.color_scheme = scheme;
                }
            } else if (*key == "accent-color") {
                std::array<double, 3> rgb{};
                const auto matched = value.read_as(
                    "(ddd)", [&rgb](dbus::Reader& r) { return read_rgb_struct(r, rgb); });
                if (!matched) {
                    return std::unexpected(matched.error());
                }
                if (*matched) {
                    change.kind = PortalSettingKind::accent_color;
                    change.accent_color = rgb;
                }
            }
            return {};
        });
    if (!val) {
        return std::unexpected(val.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return change;
}

struct DesktopPortal::Impl {
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    std::function<void()> changed;
    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<DbusLoop> bus;

    bool starting{true};
    bool read_all_done{false};
    bool available{false};
    bool has_scheme{false};
    std::uint32_t scheme{0};
    bool has_accent{false};
    std::array<double, 3> accent{};
    Appearance appearance;

    explicit Impl(std::function<void()> on_change) : changed{std::move(on_change)} {}

    ~Impl() {
        *alive = false;
        bus.reset();
        connection.reset();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] Appearance current_appearance() const {
        const std::optional<std::uint32_t> opt_scheme =
            has_scheme ? std::optional<std::uint32_t>{scheme} : std::nullopt;
        const std::optional<std::array<double, 3>> opt_accent =
            has_accent ? std::optional<std::array<double, 3>>{accent} : std::nullopt;
        return appearance_from(opt_scheme, opt_accent);
    }

    void on_read_all(std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
        read_all_done = true;
        if (!reply) {
            const dbus::CallError& err = reply.error();
            if (is_no_portal_error(err)) {
                log::info("portal: no desktop portal ({})", error_text(err));
            } else if (err.kind == dbus::CallErrorKind::disconnected) {
                if (starting) {
                    log::info("portal: no session bus ({}): the desktop's colours are not followed",
                              error_text(err));
                }
            } else {
                log::info("portal: {}", error_text(err));
            }
            return;
        }
        const std::expected<PortalAppearanceData, dbus::Error> parsed =
            parse_portal_read_all(reply->view);
        if (!parsed) {
            log::info("portal: malformed ReadAll reply ({})", parsed.error().reason);
            return;
        }
        if (!parsed->has_color_scheme && !parsed->has_accent_color) {
            log::info("portal: no appearance settings");
            return;
        }
        if (parsed->has_color_scheme) {
            has_scheme = true;
            scheme = parsed->color_scheme;
        }
        if (parsed->has_accent_color) {
            has_accent = true;
            accent = parsed->accent_color;
        }
        const Appearance fresh = current_appearance();
        const bool was_available = std::exchange(available, true);
        if (fresh != appearance || !was_available) {
            appearance = fresh;
            if (!starting && changed) {
                const std::function<void()> on_change = changed;
                on_change();
            }
        }
    }

    void on_setting_changed(const dbus::ReceivedMessage& message) {
        const std::expected<PortalSettingChange, dbus::Error> change =
            parse_portal_setting_changed(message.view);
        if (!change) {
            log::debug("portal: ignoring malformed SettingChanged ({})", change.error().reason);
            return;
        }
        if (change->kind == PortalSettingKind::color_scheme) {
            has_scheme = true;
            scheme = change->color_scheme;
        } else if (change->kind == PortalSettingKind::accent_color) {
            has_accent = true;
            accent = change->accent_color;
        } else {
            return;
        }
        const Appearance fresh = current_appearance();
        const bool was_available = std::exchange(available, true);
        if (fresh != appearance || !was_available) {
            appearance = fresh;
            if (!starting && changed) {
                const std::function<void()> on_change = changed;
                on_change();
            }
        }
    }

    void start(core::EventLoop& loop, const dbus::Address& address) {
        const dbus::Connection::TimePoint deadline = dbus::Connection::Clock::now() + kStartWait;

        std::expected<std::unique_ptr<dbus::Connection>, dbus::Error> conn =
            dbus::Connection::connect(address);
        if (!conn) {
            log::info("portal: no session bus ({}): the desktop's colours are not followed",
                      conn.error().reason);
            starting = false;
            return;
        }
        connection = std::move(*conn);

        dbus::MatchRule rule;
        rule.sender = std::string{kService};
        rule.interface = std::string{kSettings};
        rule.member = "SettingChanged";
        rule.path = std::string{kPath};
        rule.arg0 = std::string{kNamespace};
        rule.has_arg0 = true;
        const std::expected<dbus::Connection::SignalId, dbus::Error> sub = connection->add_match(
            std::move(rule), [this, guard = alive](const dbus::ReceivedMessage& message) {
                if (!*guard) {
                    return;
                }
                on_setting_changed(message);
            });
        if (!sub) {
            log::info("portal: no session bus ({}): the desktop's colours are not followed",
                      sub.error().reason);
            connection.reset();
            starting = false;
            return;
        }

        dbus::Writer body;
        if (!body.open_array("s") || !body.string(kNamespace) || !body.close()) {
            connection.reset();
            starting = false;
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = kPath,
            .interface = kSettings,
            .member = "ReadAll",
        };
        const auto sent = connection->call(
            params, body,
            [this, guard = alive](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                on_read_all(std::move(reply));
            });
        if (!sent) {
            log::info("portal: no session bus ({}): the desktop's colours are not followed",
                      sent.error().reason);
            connection.reset();
            starting = false;
            return;
        }

        // Wait up to kStartWait including connect, SASL auth, Hello, and ReadAll. If ReadAll is
        // still in flight when the deadline elapses, DbusLoop delivers its reply later.
        [[maybe_unused]] const bool answered =
            dbus::run_until(*connection, [this] { return read_all_done; }, deadline);
        starting = false;
        if (connection->lost()) {
            connection.reset();
            return;
        }
        if (!read_all_done) {
            log::info("portal: waiting for appearance (answer not ready yet)");
        }
        bus = std::make_unique<DbusLoop>(loop, *connection, "portal");
    }
};

DesktopPortal::DesktopPortal(core::EventLoop& loop, std::function<void()> changed)
    : impl_{std::make_unique<Impl>(std::move(changed))} {
    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        log::info("portal: no session bus ({}): the desktop's colours are not followed",
                  address.error().reason);
        impl_->starting = false;
        return;
    }
    impl_->start(loop, *address);
}

DesktopPortal::DesktopPortal(core::EventLoop& loop, std::function<void()> changed,
                             const dbus::Address& bus_address)
    : impl_{std::make_unique<Impl>(std::move(changed))} {
    impl_->start(loop, bus_address);
}

DesktopPortal::~DesktopPortal() = default;

bool DesktopPortal::available() const noexcept { return impl_->available; }

const Appearance& DesktopPortal::appearance() const noexcept { return impl_->appearance; }

}  // namespace nordend::platform
