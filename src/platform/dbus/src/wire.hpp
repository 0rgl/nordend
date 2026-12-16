#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <expected>
#include <string_view>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"

// What the reader, the writer and the message share about bytes on the wire.
namespace nordend::platform::dbus::wire {

// Zero bytes from `offset` to the next multiple of `align`.
constexpr std::size_t padding(std::size_t offset, std::size_t align) {
    return (align - (offset % align)) % align;
}

// An integer stored in `order`. Copied, as bytes in a buffer need not be aligned in memory.
template <class T>
T load(const std::byte* from, std::endian order) {
    T value{};
    std::memcpy(&value, from, sizeof value);
    if (order != std::endian::native) {
        value = std::byteswap(value);
    }
    return value;
}

// Writes an integer in little-endian byte order.
template <class T>
void store_le(std::byte* to, T value) {
    if constexpr (std::endian::native != std::endian::little) {
        value = std::byteswap(value);
    }
    std::memcpy(to, &value, sizeof value);
}

// UTF-8 without NUL, as every string, object path and name.
[[nodiscard]] bool is_valid_string(std::string_view text);

// Validates one complete type assuming the enclosing signature is already at the given depths.
[[nodiscard]] std::expected<void, Error> validate_single_type_at(std::string_view signature,
                                                                 int array_depth, int struct_depth);

constexpr std::size_t max_message_bytes(const Limits& limits) {
    return std::min(limits.max_message_bytes, kMaxMessageBytes);
}

constexpr std::size_t max_array_bytes(const Limits& limits) {
    return std::min(limits.max_array_bytes, kMaxArrayBytes);
}

}  // namespace nordend::platform::dbus::wire
