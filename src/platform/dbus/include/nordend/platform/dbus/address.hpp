#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "nordend/platform/dbus/error.hpp"

namespace nordend::platform::dbus {

enum class AddressKind : std::uint8_t {
    unix_path,
    unix_abstract,
};

// Parsed local D-Bus server address (only unix:path= and unix:abstract= are supported).
struct Address {
    AddressKind kind{AddressKind::unix_path};
    // Filesystem path for unix_path, or abstract socket name without the leading NUL byte.
    std::string target;
    // Optional server GUID from the address entry, empty when absent.
    std::string guid;
};

// Parses a semicolon-separated D-Bus address list and returns the first supported unix: entry.
// Non-unix transports (tcp:, nonce-tcp:, unixexec:, launchd:, autolaunch:, ...) are skipped if a
// later entry is usable, and rejected with an error otherwise.
[[nodiscard]] std::expected<Address, Error> parse_address(std::string_view spec);

// Resolves the session bus address from explicit values (empty means unset), falling back to
// `$XDG_RUNTIME_DIR/bus` when it exists as a socket.
[[nodiscard]] std::expected<Address, Error> resolve_session_bus_address(
    std::string_view env_address, std::string_view xdg_runtime_dir);

// Reads DBUS_SESSION_BUS_ADDRESS, falling back to $XDG_RUNTIME_DIR/bus if present.
[[nodiscard]] std::expected<Address, Error> session_bus_address();

// Resolves the system bus address from an explicit value, falling back to
// unix:path=/run/dbus/system_bus_socket.
[[nodiscard]] std::expected<Address, Error> resolve_system_bus_address(
    std::string_view env_address);

// Reads DBUS_SYSTEM_BUS_ADDRESS, falling back to unix:path=/run/dbus/system_bus_socket.
[[nodiscard]] std::expected<Address, Error> system_bus_address();

}  // namespace nordend::platform::dbus
