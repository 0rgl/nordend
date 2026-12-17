// Fuzzes the D-Bus client parsers (0.17.0): udisks2 GetManagedObjects, portal ReadAll /
// SettingChanged, and systemd ListUnitsByPatterns / Mount properties / FragmentPath, on both
// framed D-Bus messages and raw wire bodies in little/big endian.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/portal.hpp"
#include "nordend/platform/systemd_mounts.hpp"
#include "nordend/platform/udisks.hpp"
#include "nordend/platform/volumes.hpp"

namespace {

namespace dbus = nordend::platform::dbus;

void exercise_parsers(const dbus::MessageView& view, const dbus::Limits& limits) {
    if (const auto objects = nordend::platform::parse_managed_objects(view, limits)) {
        const auto volumes = nordend::platform::volumes_from(*objects);
        static_cast<void>(volumes);
    }
    if (const auto read_all = nordend::platform::parse_portal_read_all(view, limits)) {
        const std::optional<std::uint32_t> scheme =
            read_all->has_color_scheme ? std::optional<std::uint32_t>{read_all->color_scheme}
                                       : std::nullopt;
        const std::optional<std::array<double, 3>> accent =
            read_all->has_accent_color
                ? std::optional<std::array<double, 3>>{read_all->accent_color}
                : std::nullopt;
        const auto app = nordend::platform::appearance_from(scheme, accent);
        static_cast<void>(app);
    }
    if (const auto changed = nordend::platform::parse_portal_setting_changed(view, limits)) {
        if (changed->kind == nordend::platform::PortalSettingKind::color_scheme) {
            const auto app =
                nordend::platform::appearance_from(changed->color_scheme, std::nullopt);
            static_cast<void>(app);
        } else if (changed->kind == nordend::platform::PortalSettingKind::accent_color) {
            const auto app =
                nordend::platform::appearance_from(std::nullopt, changed->accent_color);
            static_cast<void>(app);
        }
    }
    if (const auto units = nordend::platform::parse_systemd_units(view, limits)) {
        static_cast<void>(units->size());
    }
    if (const auto props = nordend::platform::parse_systemd_mount_properties(view, limits)) {
        nordend::fs::FstabMount mount;
        static_cast<void>(nordend::platform::systemd_mount_from(*props, mount));
    }
    if (const auto fragment = nordend::platform::parse_systemd_fragment_path(view, limits)) {
        static_cast<void>(nordend::platform::is_systemd_unit_fragment(*fragment));
    }
}

void fuzz_body(std::span<const std::byte> body, std::string_view signature, std::endian order,
               const dbus::Limits& limits) {
    dbus::MessageView view;
    view.order = order;
    view.header.type = dbus::MessageType::method_return;
    view.header.serial = 1;
    view.header.reply_serial = 1;
    view.header.signature = signature;
    view.body = body;
    exercise_parsers(view, limits);
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> raw = std::as_bytes(std::span<const std::uint8_t>{data, size});
    const dbus::Limits defaults{};
    const dbus::Limits tight{.max_message_bytes = 512, .max_array_bytes = 128, .max_fds = 2};

    if (const auto view = dbus::parse_message(raw, 0, defaults)) {
        exercise_parsers(*view, defaults);
    }
    if (const auto view = dbus::parse_message(raw, 0, tight)) {
        exercise_parsers(*view, tight);
    }

    if (!raw.empty()) {
        const auto selector = static_cast<std::uint8_t>(raw.front());
        const std::span<const std::byte> body = raw.subspan(1);
        const std::endian order = (selector & 0x01U) != 0U ? std::endian::big : std::endian::little;
        const dbus::Limits& limits = (selector & 0x02U) != 0U ? tight : defaults;
        switch ((selector >> 2U) % 6U) {
            case 0:
                fuzz_body(body, "a{oa{sa{sv}}}", order, limits);
                break;
            case 1:
                fuzz_body(body, "a{sa{sv}}", order, limits);
                break;
            case 2:
                fuzz_body(body, "ssv", order, limits);
                break;
            case 3:
                fuzz_body(body, "a(ssssssouso)", order, limits);
                break;
            case 4:
                fuzz_body(body, "a{sv}", order, limits);
                break;
            default:
                fuzz_body(body, "v", order, limits);
                break;
        }
    }
    return 0;
}
