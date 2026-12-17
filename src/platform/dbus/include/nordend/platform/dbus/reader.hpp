#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"

namespace nordend::platform::dbus {

// Reads values from bytes by their signature, checking each step: alignment and zero padding,
// booleans 0 or 1, UTF-8 strings ending in one NUL, object paths, signatures, array lengths,
// descriptor indexes, one type in a variant, nesting. Strings and byte arrays are views into the
// bytes, which (and the signature) must outlive the reader. After an error every call fails with
// the same error, and at_end() is true, so loops over a container stop.
class Reader {
public:
    // `data` starts on an 8-byte boundary of its message, as a body does. `fds`: descriptors
    // the message came with, the range of `h` values.
    Reader(std::span<const std::byte> data, std::string_view signature, std::endian order,
           std::size_t fds, const Limits& limits = {});

    // The next value's type code, '\0' at the end of the container (or after an error).
    [[nodiscard]] char peek() const;
    // The next value's full single-complete-type signature, or empty at the end / after an error.
    [[nodiscard]] std::string_view next_type() const;
    [[nodiscard]] bool at_end() const;

    std::expected<std::uint8_t, Error> byte();
    std::expected<bool, Error> boolean();
    std::expected<std::int16_t, Error> int16();
    std::expected<std::uint16_t, Error> uint16();
    std::expected<std::int32_t, Error> int32();
    std::expected<std::uint32_t, Error> uint32();
    std::expected<std::int64_t, Error> int64();
    std::expected<std::uint64_t, Error> uint64();
    std::expected<double, Error> float64();
    std::expected<std::string_view, Error> string();
    std::expected<std::string_view, Error> object_path();
    std::expected<std::string_view, Error> signature();
    // An index into the message's descriptors.
    std::expected<std::uint32_t, Error> unix_fd();
    // A whole `ay` at once.
    std::expected<std::span<const std::byte>, Error> bytes();

    // Containers: enter, read their values (an array's until at_end()), leave.
    std::expected<void, Error> enter_array();
    std::expected<void, Error> enter_struct();
    std::expected<void, Error> enter_dict_entry();
    // The type of the value inside.
    std::expected<std::string_view, Error> enter_variant();
    // Fails unless every value of the container was read.
    std::expected<void, Error> leave();

    // Passes over the next value, checking it as reading would.
    std::expected<void, Error> skip();

    // Fails unless the whole signature was read and no byte is left.
    std::expected<void, Error> finish();

private:
    enum class Kind : std::uint8_t { top, array, structure, dict_entry, variant };

    struct Frame {
        std::string_view types;  // the container's types; an array's element type
        std::size_t end{0};      // the container's values end by this byte
        std::uint16_t at{0};     // the next type code in `types`
        std::uint16_t step{0};   // type codes the parent passes when the container is left
        Kind kind{Kind::top};
    };

    [[nodiscard]] bool failed() const { return !error_.reason.empty(); }

    [[nodiscard]] Frame& current() { return frames_.at(frame_count_ - 1); }

    [[nodiscard]] const Frame& current() const { return frames_.at(frame_count_ - 1); }

    bool fail(std::string_view reason);
    std::unexpected<Error> refuse(std::string_view reason);
    bool expect(char code);
    bool align(std::size_t boundary);
    std::span<const std::byte> take(std::size_t count);
    void advance(std::size_t step);
    bool open(Kind kind, std::string_view types, std::size_t end, std::size_t step);
    bool enter_struct_like(char code, Kind kind);
    std::expected<std::string_view, Error> text(char code);
    std::expected<std::string_view, Error> raw_signature();

    template <class T>
    std::expected<T, Error> fixed(char code);

    std::span<const std::byte> data_;
    std::endian order_;
    std::size_t fds_;
    std::size_t max_array_;
    std::size_t offset_{0};
    std::size_t frame_count_{1};
    std::array<Frame, static_cast<std::size_t>(kMaxDepth) + 1> frames_{};
    Error error_;
};

}  // namespace nordend::platform::dbus
