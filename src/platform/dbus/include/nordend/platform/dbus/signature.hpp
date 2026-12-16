#pragma once

#include <cstddef>
#include <expected>
#include <string_view>

#include "nordend/platform/dbus/error.hpp"

namespace nordend::platform::dbus {

// A signature: any number of single complete types (none too), at most 255 bytes, arrays and
// structs nested 32 deep at most each, dict entries only as an array's element with a basic key.
[[nodiscard]] std::expected<void, Error> validate_signature(std::string_view signature);

// A signature holding exactly one single complete type, as a variant's.
[[nodiscard]] std::expected<void, Error> validate_single_type(std::string_view signature);

// Bytes of the single complete type that starts a valid signature.
[[nodiscard]] std::size_t single_type_length(std::string_view signature);

// The boundary a value of the type starting with `code` begins on.
[[nodiscard]] std::size_t alignment(char code);

// Bytes of a value of type `code` when every value of it has the same size, else 0.
[[nodiscard]] std::size_t fixed_size(char code);

// y b n q i u x t d s o g h: the types a dict entry's key may have.
[[nodiscard]] bool is_basic(char code);

}  // namespace nordend::platform::dbus
