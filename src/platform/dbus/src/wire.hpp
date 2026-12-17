#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string>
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

struct FramePrefix {
    std::endian order{std::endian::little};
    std::size_t fields_length{0};
    std::size_t header_end{0};
    std::size_t body_length{0};
    std::size_t total_size{0};
};

// Computes wire framing bounds from the 16-byte fixed prefix against the specification maxima.
[[nodiscard]] std::expected<FramePrefix, Error> frame_prefix(std::span<const std::byte> prefix);

// Streaming O(1)-memory scanner for the UNIX_FDS header field in a(yv) bytes [16, 16 + fields_len).
class HeaderFdScanner {
public:
    void start(std::endian order, std::size_t fields_length) noexcept;
    void reset() noexcept;

    [[nodiscard]] bool feed(std::span<const std::byte> data);

    [[nodiscard]] bool done() const noexcept { return done_; }

    [[nodiscard]] bool failed() const noexcept { return failed_; }

    [[nodiscard]] std::uint32_t unix_fds() const noexcept { return unix_fds_; }

private:
    enum class Kind : std::uint8_t { fields, array, structure, variant };
    enum class Pending : std::uint8_t {
        none,
        field_code,
        sig_len,
        sig_bytes,
        u32_fd,
        u32_str,
        u8_sig,
        u32_arr,
    };

    struct Frame {
        std::uint32_t sig_offset{0};
        std::uint16_t sig_len{0};
        std::uint16_t at{0};
        std::uint16_t step{0};
        std::size_t end{0};
        Kind kind{Kind::fields};
        bool capture_u32{false};
    };

    [[nodiscard]] bool fail() noexcept {
        failed_ = true;
        return false;
    }

    [[nodiscard]] Frame& current() noexcept { return frames_.at(frame_count_ - 1); }

    [[nodiscard]] const Frame& current() const noexcept { return frames_.at(frame_count_ - 1); }

    [[nodiscard]] std::string_view current_types() const noexcept;
    [[nodiscard]] bool at_end() const noexcept;
    void advance(std::size_t step) noexcept;
    [[nodiscard]] bool open(Kind kind, std::uint32_t sig_offset, std::uint16_t sig_len,
                            std::size_t end, std::size_t step, bool capture_u32) noexcept;
    [[nodiscard]] bool on_bytes(Pending action, std::size_t count);
    [[nodiscard]] bool step();

    std::endian order_{std::endian::little};
    std::size_t offset_{0};
    std::size_t fields_end_{0};
    std::size_t skip_{0};
    std::size_t want_{0};
    std::size_t have_{0};
    Pending pending_{Pending::none};
    std::uint8_t field_code_{0};
    std::uint32_t unix_fds_{0};
    bool seen_unix_fds_{false};
    bool done_{false};
    bool failed_{false};
    std::size_t frame_count_{0};
    std::array<Frame, static_cast<std::size_t>(kMaxDepth) + 1> frames_{};
    std::array<std::byte, kMaxSignatureBytes + 1> buf_{};
    std::string sig_pool_;
};

// Extracts the UNIX_FDS header field count from at least header_end bytes against the
// specification maxima, skipping other fields without semantic header validation.
[[nodiscard]] std::expected<std::uint32_t, Error> header_unix_fds(
    std::span<const std::byte> header_bytes);

}  // namespace nordend::platform::dbus::wire
