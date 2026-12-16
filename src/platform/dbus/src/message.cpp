#include "nordend/platform/dbus/message.hpp"

#include <algorithm>
#include <cstring>

#include "nordend/platform/dbus/names.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {
namespace {

enum class FieldCode : std::uint8_t {
    invalid = 0,
    path = 1,
    interface = 2,
    member = 3,
    error_name = 4,
    reply_serial = 5,
    destination = 6,
    sender = 7,
    signature = 8,
    unix_fds = 9,
};

struct FixedHeader {
    std::endian order{std::endian::little};
    MessageType type{MessageType::method_call};
    std::uint8_t flags{0};
    std::uint32_t body_length{0};
    std::uint32_t serial{0};
    std::uint32_t fields_length{0};
    std::size_t header_end{0};
    std::size_t total_size{0};
};

std::expected<FixedHeader, Error> parse_prefix(std::span<const std::byte> prefix,
                                               const Limits& limits) {
    if (prefix.size() < kHeaderPrefixBytes) {
        return std::unexpected(Error{"message shorter than its header"});
    }
    std::endian order = std::endian::little;
    const auto endian_byte = std::to_integer<char>(prefix[0]);
    if (endian_byte == 'l') {
        order = std::endian::little;
    } else if (endian_byte == 'B') {
        order = std::endian::big;
    } else {
        return std::unexpected(Error{"unknown byte order"});
    }

    const auto raw_type = std::to_integer<std::uint8_t>(prefix[1]);
    if (raw_type < 1 || raw_type > 4) {
        return std::unexpected(Error{"unknown message type"});
    }
    const auto flags = std::to_integer<std::uint8_t>(prefix[2]);
    if (std::to_integer<std::uint8_t>(prefix[3]) != kProtocolVersion) {
        return std::unexpected(Error{"unsupported protocol version"});
    }

    const auto body_length = wire::load<std::uint32_t>(prefix.data() + 4, order);
    const auto serial = wire::load<std::uint32_t>(prefix.data() + 8, order);
    const auto fields_length = wire::load<std::uint32_t>(prefix.data() + 12, order);
    if (serial == 0) {
        return std::unexpected(Error{"message serial is zero"});
    }
    if (fields_length > wire::max_array_bytes(limits)) {
        return std::unexpected(Error{"header fields array longer than the limit"});
    }

    const std::uint64_t unpadded = std::uint64_t{kHeaderPrefixBytes} + fields_length;
    const std::uint64_t pad = (8 - (unpadded % 8)) % 8;
    const std::uint64_t header_end = unpadded + pad;
    const std::uint64_t total = header_end + body_length;
    if (total > wire::max_message_bytes(limits)) {
        return std::unexpected(Error{"message longer than the limit"});
    }

    return FixedHeader{.order = order,
                       .type = static_cast<MessageType>(raw_type),
                       .flags = flags,
                       .body_length = body_length,
                       .serial = serial,
                       .fields_length = fields_length,
                       .header_end = static_cast<std::size_t>(header_end),
                       .total_size = static_cast<std::size_t>(total)};
}

std::expected<void, Error> validate_required_fields(const Header& header) {
    switch (header.type) {
        case MessageType::method_call:
            if (header.path.empty() || header.member.empty()) {
                return std::unexpected(Error{"method call missing path or member"});
            }
            return {};
        case MessageType::method_return:
            if (header.reply_serial == 0) {
                return std::unexpected(Error{"method return missing reply serial"});
            }
            return {};
        case MessageType::error:
            if (header.error_name.empty() || header.reply_serial == 0) {
                return std::unexpected(Error{"error message missing error name or reply serial"});
            }
            return {};
        case MessageType::signal:
            if (header.path.empty() || header.interface.empty() || header.member.empty()) {
                return std::unexpected(Error{"signal missing path, interface or member"});
            }
            return {};
    }
    return std::unexpected(Error{"unknown message type"});
}

std::expected<void, Error> validate_outgoing_header(const Header& header) {
    if (header.serial == 0) {
        return std::unexpected(Error{"message serial is zero"});
    }
    if (!header.path.empty() && !is_object_path(header.path)) {
        return std::unexpected(Error{"invalid object path in header"});
    }
    if (!header.interface.empty() && !is_interface_name(header.interface)) {
        return std::unexpected(Error{"invalid interface name in header"});
    }
    if (!header.member.empty() && !is_member_name(header.member)) {
        return std::unexpected(Error{"invalid member name in header"});
    }
    if (!header.error_name.empty() && !is_error_name(header.error_name)) {
        return std::unexpected(Error{"invalid error name in header"});
    }
    if (!header.destination.empty() && !is_bus_name(header.destination)) {
        return std::unexpected(Error{"invalid destination bus name in header"});
    }
    if (!header.sender.empty() && !is_bus_name(header.sender)) {
        return std::unexpected(Error{"invalid sender bus name in header"});
    }
    return validate_required_fields(header);
}

std::expected<void, Error> read_header_field(Reader& reader, std::uint8_t code,
                                             std::string_view vtype, Header& header,
                                             std::uint16_t& seen) {
    if (code == static_cast<std::uint8_t>(FieldCode::invalid)) {
        return std::unexpected(Error{"invalid header field code"});
    }
    if (code > static_cast<std::uint8_t>(FieldCode::unix_fds)) {
        // Unknown header fields must be accepted and ignored per specification, while still
        // checking that their marshalled value is well-formed.
        return reader.skip();
    }
    const auto bit = static_cast<std::uint16_t>(1U << code);
    if ((seen & bit) != 0U) {
        return std::unexpected(Error{"duplicate header field"});
    }
    seen = static_cast<std::uint16_t>(seen | bit);

    switch (static_cast<FieldCode>(code)) {
        case FieldCode::path: {
            if (vtype != "o") {
                return std::unexpected(Error{"header field PATH has wrong type"});
            }
            const auto value = reader.object_path();
            if (!value) {
                return std::unexpected(value.error());
            }
            header.path = *value;
            return {};
        }
        case FieldCode::interface: {
            if (vtype != "s") {
                return std::unexpected(Error{"header field INTERFACE has wrong type"});
            }
            const auto value = reader.string();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (!is_interface_name(*value)) {
                return std::unexpected(Error{"invalid interface name in header"});
            }
            header.interface = *value;
            return {};
        }
        case FieldCode::member: {
            if (vtype != "s") {
                return std::unexpected(Error{"header field MEMBER has wrong type"});
            }
            const auto value = reader.string();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (!is_member_name(*value)) {
                return std::unexpected(Error{"invalid member name in header"});
            }
            header.member = *value;
            return {};
        }
        case FieldCode::error_name: {
            if (vtype != "s") {
                return std::unexpected(Error{"header field ERROR_NAME has wrong type"});
            }
            const auto value = reader.string();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (!is_error_name(*value)) {
                return std::unexpected(Error{"invalid error name in header"});
            }
            header.error_name = *value;
            return {};
        }
        case FieldCode::reply_serial: {
            if (vtype != "u") {
                return std::unexpected(Error{"header field REPLY_SERIAL has wrong type"});
            }
            const auto value = reader.uint32();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (*value == 0) {
                return std::unexpected(Error{"reply serial is zero"});
            }
            header.reply_serial = *value;
            return {};
        }
        case FieldCode::destination: {
            if (vtype != "s") {
                return std::unexpected(Error{"header field DESTINATION has wrong type"});
            }
            const auto value = reader.string();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (!is_bus_name(*value)) {
                return std::unexpected(Error{"invalid destination bus name in header"});
            }
            header.destination = *value;
            return {};
        }
        case FieldCode::sender: {
            if (vtype != "s") {
                return std::unexpected(Error{"header field SENDER has wrong type"});
            }
            const auto value = reader.string();
            if (!value) {
                return std::unexpected(value.error());
            }
            if (!is_bus_name(*value)) {
                return std::unexpected(Error{"invalid sender bus name in header"});
            }
            header.sender = *value;
            return {};
        }
        case FieldCode::signature: {
            if (vtype != "g") {
                return std::unexpected(Error{"header field SIGNATURE has wrong type"});
            }
            const auto value = reader.signature();
            if (!value) {
                return std::unexpected(value.error());
            }
            header.signature = *value;
            return {};
        }
        case FieldCode::unix_fds: {
            if (vtype != "u") {
                return std::unexpected(Error{"header field UNIX_FDS has wrong type"});
            }
            const auto value = reader.uint32();
            if (!value) {
                return std::unexpected(value.error());
            }
            header.unix_fds = *value;
            return {};
        }
        case FieldCode::invalid:
            return std::unexpected(Error{"invalid header field code"});
    }
    return std::unexpected(Error{"invalid header field code"});
}

std::expected<void, Error> write_field_string(Writer& head, FieldCode code,
                                              std::string_view value) {
    if (value.empty()) {
        return {};
    }
    if (auto ok = head.open_struct(); !ok) {
        return ok;
    }
    if (auto ok = head.byte(static_cast<std::uint8_t>(code)); !ok) {
        return ok;
    }
    if (auto ok = head.open_variant("s"); !ok) {
        return ok;
    }
    if (auto ok = head.string(value); !ok) {
        return ok;
    }
    if (auto ok = head.close(); !ok) {
        return ok;
    }
    return head.close();
}

std::expected<void, Error> write_field_path(Writer& head, std::string_view value) {
    if (value.empty()) {
        return {};
    }
    if (auto ok = head.open_struct(); !ok) {
        return ok;
    }
    if (auto ok = head.byte(static_cast<std::uint8_t>(FieldCode::path)); !ok) {
        return ok;
    }
    if (auto ok = head.open_variant("o"); !ok) {
        return ok;
    }
    if (auto ok = head.object_path(value); !ok) {
        return ok;
    }
    if (auto ok = head.close(); !ok) {
        return ok;
    }
    return head.close();
}

std::expected<void, Error> write_field_signature(Writer& head, std::string_view value) {
    if (value.empty()) {
        return {};
    }
    if (auto ok = head.open_struct(); !ok) {
        return ok;
    }
    if (auto ok = head.byte(static_cast<std::uint8_t>(FieldCode::signature)); !ok) {
        return ok;
    }
    if (auto ok = head.open_variant("g"); !ok) {
        return ok;
    }
    if (auto ok = head.signature(value); !ok) {
        return ok;
    }
    if (auto ok = head.close(); !ok) {
        return ok;
    }
    return head.close();
}

std::expected<void, Error> write_field_uint32(Writer& head, FieldCode code, std::uint32_t value) {
    if (value == 0) {
        return {};
    }
    if (auto ok = head.open_struct(); !ok) {
        return ok;
    }
    if (auto ok = head.byte(static_cast<std::uint8_t>(code)); !ok) {
        return ok;
    }
    if (auto ok = head.open_variant("u"); !ok) {
        return ok;
    }
    if (auto ok = head.uint32(value); !ok) {
        return ok;
    }
    if (auto ok = head.close(); !ok) {
        return ok;
    }
    return head.close();
}

}  // namespace

Reader MessageView::reader(const Limits& limits) const {
    return Reader{body, header.signature, order, header.unix_fds, limits};
}

std::expected<std::size_t, Error> message_size(std::span<const std::byte> prefix,
                                               const Limits& limits) {
    return parse_prefix(prefix, limits).transform([](const FixedHeader& fixed) {
        return fixed.total_size;
    });
}

std::expected<MessageView, Error> parse_message(std::span<const std::byte> data,
                                                std::size_t attached_fds, const Limits& limits) {
    const std::expected<FixedHeader, Error> fixed = parse_prefix(data, limits);
    if (!fixed) {
        return std::unexpected(fixed.error());
    }
    if (data.size() < fixed->total_size) {
        return std::unexpected(Error{"message truncated"});
    }
    if (data.size() > fixed->total_size) {
        return std::unexpected(Error{"bytes after the message"});
    }

    const std::size_t fields_end = kHeaderPrefixBytes + fixed->fields_length;
    const std::span<const std::byte> header_pad =
        data.subspan(fields_end, fixed->header_end - fields_end);
    if (std::ranges::any_of(header_pad, [](std::byte b) { return b != std::byte{0}; })) {
        return std::unexpected(Error{"header padding is not zero"});
    }

    Header header{};
    header.type = fixed->type;
    header.flags = fixed->flags;
    header.serial = fixed->serial;

    // Parse the whole unpadded header with the spec's signature "yyyyuua(yv)" so alignment of
    // every (yv) struct at offset 16 matches the wire layout directly.
    Reader reader{data.subspan(0, fields_end), "yyyyuua(yv)", fixed->order, 0, limits};
    for (int i = 0; i < 4; ++i) {
        if (const auto ok = reader.byte(); !ok) {
            return std::unexpected(ok.error());
        }
    }
    if (const auto ok = reader.uint32(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = reader.uint32(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = reader.enter_array(); !ok) {
        return std::unexpected(ok.error());
    }

    std::uint16_t seen = 0;
    while (!reader.at_end()) {
        if (const auto ok = reader.enter_struct(); !ok) {
            return std::unexpected(ok.error());
        }
        const std::expected<std::uint8_t, Error> code = reader.byte();
        if (!code) {
            return std::unexpected(code.error());
        }
        const std::expected<std::string_view, Error> vtype = reader.enter_variant();
        if (!vtype) {
            return std::unexpected(vtype.error());
        }
        if (const auto ok = read_header_field(reader, *code, *vtype, header, seen); !ok) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = reader.leave(); !ok) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = reader.leave(); !ok) {
            return std::unexpected(ok.error());
        }
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = reader.finish(); !ok) {
        return std::unexpected(ok.error());
    }

    if (const auto ok = validate_required_fields(header); !ok) {
        return std::unexpected(ok.error());
    }
    if (header.unix_fds > limits.max_fds) {
        return std::unexpected(Error{"too many file descriptors"});
    }
    if (header.unix_fds > attached_fds) {
        return std::unexpected(Error{"fewer file descriptors than the header claims"});
    }
    if (header.signature.empty() && fixed->body_length != 0) {
        return std::unexpected(Error{"body present without a signature"});
    }
    if (!header.signature.empty() && fixed->body_length == 0) {
        return std::unexpected(Error{"signature present with empty body"});
    }

    return MessageView{.order = fixed->order,
                       .header = header,
                       .body = data.subspan(fixed->header_end, fixed->body_length)};
}

std::expected<void, Error> validate_body(const MessageView& message, const Limits& limits) {
    Reader reader = message.reader(limits);
    while (!reader.at_end()) {
        if (const auto ok = reader.skip(); !ok) {
            return ok;
        }
    }
    return reader.finish();
}

std::expected<Message, Error> build_message(const Header& header, const Writer& body,
                                            const Limits& limits) {
    if (const auto ok = body.finish(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = validate_outgoing_header(header); !ok) {
        return std::unexpected(ok.error());
    }
    if (!header.signature.empty() && header.signature != body.body_signature()) {
        return std::unexpected(Error{"header signature does not match body"});
    }
    const std::size_t fd_count = body.fds().size();
    if (header.unix_fds != 0 && header.unix_fds != fd_count) {
        return std::unexpected(Error{"header unix_fds does not match body"});
    }
    if (fd_count > limits.max_fds) {
        return std::unexpected(Error{"too many file descriptors"});
    }
    const std::size_t max_bytes = wire::max_message_bytes(limits);
    const std::size_t body_len = body.data().size();
    if (body_len > max_bytes) {
        return std::unexpected(Error{"message longer than the limit"});
    }

    Writer head{limits};
    const auto failed = [](const std::expected<void, Error>& step) { return !step; };
    if (failed(head.byte(static_cast<std::uint8_t>('l'))) ||
        failed(head.byte(static_cast<std::uint8_t>(header.type))) ||
        failed(head.byte(header.flags)) || failed(head.byte(kProtocolVersion)) ||
        failed(head.uint32(static_cast<std::uint32_t>(body_len))) ||
        failed(head.uint32(header.serial)) || failed(head.open_array("(yv)")) ||
        failed(write_field_path(head, header.path)) ||
        failed(write_field_string(head, FieldCode::interface, header.interface)) ||
        failed(write_field_string(head, FieldCode::member, header.member)) ||
        failed(write_field_string(head, FieldCode::error_name, header.error_name)) ||
        failed(write_field_uint32(head, FieldCode::reply_serial, header.reply_serial)) ||
        failed(write_field_string(head, FieldCode::destination, header.destination)) ||
        failed(write_field_string(head, FieldCode::sender, header.sender)) ||
        failed(write_field_signature(head, body.body_signature())) ||
        failed(
            write_field_uint32(head, FieldCode::unix_fds, static_cast<std::uint32_t>(fd_count))) ||
        failed(head.close())) {
        return std::unexpected(head.finish().error());
    }
    if (const auto ok = head.finish(); !ok) {
        return std::unexpected(ok.error());
    }

    const std::span<const std::byte> head_bytes = head.data();
    const std::size_t pad = wire::padding(head_bytes.size(), 8);
    if (head_bytes.size() > max_bytes || pad > max_bytes - head_bytes.size() ||
        body_len > max_bytes - head_bytes.size() - pad) {
        return std::unexpected(Error{"message longer than the limit"});
    }

    Message message;
    message.bytes.resize(head_bytes.size() + pad + body_len, std::byte{0});
    std::memcpy(message.bytes.data(), head_bytes.data(), head_bytes.size());
    if (body_len != 0) {
        std::memcpy(message.bytes.data() + head_bytes.size() + pad, body.data().data(), body_len);
    }
    message.fds.assign(body.fds().begin(), body.fds().end());
    return message;
}

std::expected<Message, Error> build_message(const Header& header, const Limits& limits) {
    const Writer empty{limits};
    return build_message(header, empty, limits);
}

}  // namespace nordend::platform::dbus
