#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"

namespace nordend::platform {

// Upper bound on unit entries accepted from one ListUnitsByPatterns reply.
inline constexpr std::size_t kMaxSystemdUnits = 4096;
inline constexpr std::size_t kMaxSystemdPathBytes = 4096;
inline constexpr std::size_t kMaxSystemdWhatBytes = 4096;
inline constexpr std::size_t kMaxSystemdTypeBytes = 128;

// One `.mount` unit returned by org.freedesktop.systemd1.Manager.ListUnitsByPatterns
// (`a(ssssssouso)`).
struct SystemdUnitEntry {
    std::string name;
    std::string path;

    bool operator==(const SystemdUnitEntry&) const = default;
};

// Properties extracted from
// org.freedesktop.DBus.Properties.GetAll("org.freedesktop.systemd1.Mount").
struct SystemdMountProperties {
    std::string where;
    std::string what;
    std::string type;
    std::string options;

    bool operator==(const SystemdMountProperties&) const = default;
};

// Parses an org.freedesktop.systemd1.Manager.ListUnitsByPatterns reply (`a(ssssssouso)`).
// Keeps `.mount` unit entries (other unit suffixes are ignored). Rejects malformed messages or
// replies exceeding kMaxSystemdUnits entries.
[[nodiscard]] std::expected<std::vector<SystemdUnitEntry>, dbus::Error> parse_systemd_units(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Parses an org.freedesktop.DBus.Properties.GetAll("org.freedesktop.systemd1.Mount") reply
// (`a{sv}`). Unknown keys and wrong-typed variants are validated and skipped, keeping empty
// defaults; structural wire errors reject the reply.
[[nodiscard]] std::expected<SystemdMountProperties, dbus::Error> parse_systemd_mount_properties(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Parses an org.freedesktop.DBus.Properties.Get("org.freedesktop.systemd1.Unit", "FragmentPath")
// reply (`v`). Rejects non-string variants, relative non-empty paths, and malformed replies.
[[nodiscard]] std::expected<std::string, dbus::Error> parse_systemd_fragment_path(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// True when path lies inside a standard systemd unit directory, ends in `.mount` or
// `.automount`, fits within kMaxSystemdPathBytes, and contains no `..` component.
[[nodiscard]] bool is_systemd_unit_fragment(std::string_view path);

// Converts systemd mount properties into an fs::FstabMount when they describe a network filesystem
// mounted at an absolute non-root path (`Where`), returning false otherwise.
[[nodiscard]] bool systemd_mount_from(const SystemdMountProperties& props, fs::FstabMount& out);

// Follows network `.mount` units from systemd on the system bus, keeping a current list for
// fs::missing_mount(). Every call is asynchronous with kNoAutoStart and a shared per-refresh
// deadline (default 2 s); systemd units are never loaded or started. Without a system bus or
// systemd at start (containers, non-systemd setups), logs once and leaves mounts() empty without
// retrying. After losing a working connection, keeps the last snapshot and reconnects with
// exponential backoff (including when org.freedesktop.systemd1 is not yet back on the bus) until
// systemd answers and refreshes the snapshot.
//
// Loop thread only. Must not outlive the loop.
class SystemdMounts {
public:
    static constexpr std::chrono::milliseconds kDefaultReconnectInitial{std::chrono::seconds{1}};
    static constexpr std::chrono::milliseconds kDefaultReconnectMax{std::chrono::seconds{30}};

    using Changed = std::function<void(const std::vector<fs::FstabMount>&)>;
    using FragmentExists = std::function<bool(const std::string&)>;

    // changed runs on the loop thread whenever mounts() changes.
    SystemdMounts(core::EventLoop& loop, Changed changed);
    // Connects to an explicit D-Bus address (for tests on a private dbus-daemon).
    // When fragment_exists is set, it replaces ::access() after is_systemd_unit_fragment().
    SystemdMounts(core::EventLoop& loop, Changed changed, const dbus::Address& bus_address,
                  std::chrono::milliseconds read_timeout = std::chrono::seconds{2},
                  std::chrono::milliseconds settle = std::chrono::milliseconds{150},
                  FragmentExists fragment_exists = {},
                  std::chrono::milliseconds reconnect_initial = kDefaultReconnectInitial,
                  std::chrono::milliseconds reconnect_max = kDefaultReconnectMax);
    ~SystemdMounts();

    SystemdMounts(const SystemdMounts&) = delete;
    SystemdMounts& operator=(const SystemdMounts&) = delete;
    SystemdMounts(SystemdMounts&&) = delete;
    SystemdMounts& operator=(SystemdMounts&&) = delete;

    [[nodiscard]] bool available() const noexcept;

    [[nodiscard]] bool busy() const noexcept;

    [[nodiscard]] const std::vector<fs::FstabMount>& mounts() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nordend::platform
