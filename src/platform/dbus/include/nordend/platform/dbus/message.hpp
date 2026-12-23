#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

#include "nordend/core/secret.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform::dbus {

// Fixed header (12 bytes) plus the header fields array length (4 bytes): enough to compute a
// message's total byte length before reading the rest of it from a socket.
inline constexpr std::size_t kHeaderPrefixBytes = 16;
inline constexpr std::uint8_t kProtocolVersion = 1;

enum class MessageType : std::uint8_t {
    method_call = 1,
    method_return = 2,
    error = 3,
    signal = 4,
};

// Message flags (header byte 2). Unknown flag bits are ignored when reading, per specification.
inline constexpr std::uint8_t kNoReplyExpected = 0x01;
inline constexpr std::uint8_t kNoAutoStart = 0x02;
inline constexpr std::uint8_t kAllowInteractiveAuthorization = 0x04;

// Decoded or outgoing message header. Absent text fields are empty; absent reply_serial and
// unix_fds are 0 (0 is never a valid serial on D-Bus).
struct Header {
    MessageType type{MessageType::method_call};
    std::uint8_t flags{0};
    std::uint32_t serial{0};
    std::uint32_t reply_serial{0};
    std::uint32_t unix_fds{0};
    std::string_view path;
    std::string_view interface;
    std::string_view member;
    std::string_view error_name;
    std::string_view destination;
    std::string_view sender;
    std::string_view signature;
};

// Zero-copy view of a parsed message. All views point into the buffer passed to parse_message(),
// which must outlive the MessageView and any Reader created from it.
struct MessageView {
    std::endian order{std::endian::little};
    Header header;
    std::span<const std::byte> body;

    // A reader over `body`, using `header.signature`, `order` and `header.unix_fds`.
    [[nodiscard]] Reader reader(const Limits& limits = {}) const;
};

// Owned encoded message ready to be sent over a transport, with its accompanying descriptors.
struct Message {
    core::WipedVector<std::byte> bytes;
    std::vector<int> fds;
};

// Total byte length of a message from its first 16 bytes. Rejects malformed fixed headers and
// messages or header-field arrays larger than `limits` before the caller reads the rest.
[[nodiscard]] std::expected<std::size_t, Error> message_size(std::span<const std::byte> prefix,
                                                             const Limits& limits = {});

// Parses and validates a complete message header and locates its body. Does not parse the body
// itself; use `view.reader(limits)` or `validate_body(view, limits)`. `attached_fds` is the number
// of file descriptors received alongside the message; fails if the header claims more.
[[nodiscard]] std::expected<MessageView, Error> parse_message(std::span<const std::byte> data,
                                                              std::size_t attached_fds = 0,
                                                              const Limits& limits = {});

// Walks and validates every value in `message.body` according to `message.header.signature`.
[[nodiscard]] std::expected<void, Error> validate_body(const MessageView& message,
                                                       const Limits& limits = {});

// Encodes a complete little-endian message (header + 8-byte alignment padding + body).
// `header.signature` may be left empty (filled from `body.body_signature()`) or must match it.
// `header.unix_fds` may be left 0 (filled from `body.fds().size()`) or must match it.
[[nodiscard]] std::expected<Message, Error> build_message(const Header& header, const Writer& body,
                                                          const Limits& limits = {});

// Encodes a message with an empty body.
[[nodiscard]] std::expected<Message, Error> build_message(const Header& header,
                                                          const Limits& limits = {});

}  // namespace nordend::platform::dbus
