#pragma once

#include <string_view>

namespace nordend::platform::dbus {

// Why bytes were refused, or a value could not be written: a string literal, for the log.
struct Error {
    std::string_view reason;
};

}  // namespace nordend::platform::dbus
