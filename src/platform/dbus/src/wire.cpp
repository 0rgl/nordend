#include "wire.hpp"

#include <string_view>

#include "nordend/core/utf8.hpp"

namespace nordend::platform::dbus::wire {

bool is_valid_string(std::string_view text) {
    return !text.contains('\0') && core::valid_utf8(text);
}

}  // namespace nordend::platform::dbus::wire
