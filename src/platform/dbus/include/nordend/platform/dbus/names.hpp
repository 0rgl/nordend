#pragma once

#include <string_view>

// The names a message carries, as the specification's "Valid Names" has them.
namespace nordend::platform::dbus {

// "/" or "/a/b_2": elements of [A-Za-z0-9_], none empty, no "/" at the end.
[[nodiscard]] bool is_object_path(std::string_view path);

// "org.freedesktop.DBus": two elements or more of [A-Za-z0-9_], none starting with a digit, at
// most 255 bytes. Error names are the same.
[[nodiscard]] bool is_interface_name(std::string_view name);
[[nodiscard]] bool is_error_name(std::string_view name);

// "GetManagedObjects": [A-Za-z0-9_], not starting with a digit, 1 to 255 bytes.
[[nodiscard]] bool is_member_name(std::string_view name);

// A unique name, ":1.42", or a well-known one, "org.freedesktop.UDisks2": two elements or more of
// [A-Za-z0-9_-], those of a well-known name not starting with a digit, at most 255 bytes.
[[nodiscard]] bool is_bus_name(std::string_view name);

}  // namespace nordend::platform::dbus
