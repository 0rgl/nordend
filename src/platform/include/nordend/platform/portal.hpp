#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"

namespace nordend::platform {

// The desktop's look as the freedesktop portal tells it (org.freedesktop.portal.Settings,
// namespace org.freedesktop.appearance), which GNOME and Plasma both fill in.
struct Appearance {
    // color-scheme: 0 no preference, 1 dark, 2 light. No preference reads as light, as GTK and
    // Qt apps read it.
    bool dark{false};
    // accent-color, sRGB components 0 to 1; none when the desktop has no accent.
    std::optional<std::array<double, 3>> accent;

    bool operator==(const Appearance&) const = default;
};

// The portal's values, checked: an unknown scheme is no preference, an accent outside 0..1 (the
// portal's way of saying "unset") is none.
[[nodiscard]] Appearance appearance_from(std::optional<std::uint32_t> color_scheme,
                                         std::optional<std::array<double, 3>> accent);

// Values extracted from an org.freedesktop.portal.Settings.ReadAll reply for
// org.freedesktop.appearance.
struct PortalAppearanceData {
    bool has_color_scheme{false};
    std::uint32_t color_scheme{0};
    bool has_accent_color{false};
    std::array<double, 3> accent_color{};
};

enum class PortalSettingKind : std::uint8_t {
    ignored,
    color_scheme,
    accent_color,
};

// Change extracted from an org.freedesktop.portal.Settings.SettingChanged signal (`ssv`).
struct PortalSettingChange {
    PortalSettingKind kind{PortalSettingKind::ignored};
    std::uint32_t color_scheme{0};
    std::array<double, 3> accent_color{};
};

// Parses an org.freedesktop.portal.Settings.ReadAll reply (`a{sa{sv}}`). Unknown namespaces,
// unknown keys, and wrong-typed variants are skipped; wire errors reject the whole reply.
[[nodiscard]] std::expected<PortalAppearanceData, dbus::Error> parse_portal_read_all(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Parses an org.freedesktop.portal.Settings.SettingChanged signal (`ssv`). Only `color-scheme` as
// `u` and `accent-color` as `(ddd)` under org.freedesktop.appearance produce a change; other
// namespaces, keys, and variant types are ignored.
[[nodiscard]] std::expected<PortalSettingChange, dbus::Error> parse_portal_setting_changed(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Reads the appearance at start (waiting a moment for the portal, so the first frame has the
// right colours) and follows its changes. Without a session bus or a portal, available() is
// false and nothing else happens.
//
// Loop thread only. Must not outlive the loop.
class DesktopPortal {
public:
    // changed runs when appearance() changed after the start.
    DesktopPortal(core::EventLoop& loop, std::function<void()> changed);
    // Connects to an explicit D-Bus address (for tests on a private dbus-daemon).
    DesktopPortal(core::EventLoop& loop, std::function<void()> changed,
                  const dbus::Address& bus_address);
    ~DesktopPortal();

    DesktopPortal(const DesktopPortal&) = delete;
    DesktopPortal& operator=(const DesktopPortal&) = delete;
    DesktopPortal(DesktopPortal&&) = delete;
    DesktopPortal& operator=(DesktopPortal&&) = delete;

    // The portal answered; until then (or without one) appearance() means nothing.
    [[nodiscard]] bool available() const noexcept;

    [[nodiscard]] const Appearance& appearance() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nordend::platform
