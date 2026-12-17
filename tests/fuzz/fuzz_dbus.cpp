// Fuzzes the D-Bus message format (0.17.0): arbitrary bytes with varying descriptor counts and
// limits, plus full decode -> re-encode -> decode round-trip verification on every valid message.
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string_view>
#include <utility>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/signature.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "wire.hpp"

namespace {

namespace dbus = nordend::platform::dbus;

void require(bool condition) {
    if (!condition) {
        __builtin_trap();
    }
}

// Copies one complete value of `type` from `reader` into `writer`. Returns false if the input
// body itself is malformed; traps if `reader` accepted a value that `writer` refuses.
bool copy_value(  // NOLINT(misc-no-recursion): depth <= kMaxDepth
    dbus::Reader& reader, dbus::Writer& writer, std::string_view type) {
    switch (type.front()) {
        case 'y': {
            const auto v = reader.byte();
            if (!v) {
                return false;
            }
            require(writer.byte(*v).has_value());
            return true;
        }
        case 'b': {
            const auto v = reader.boolean();
            if (!v) {
                return false;
            }
            require(writer.boolean(*v).has_value());
            return true;
        }
        case 'n': {
            const auto v = reader.int16();
            if (!v) {
                return false;
            }
            require(writer.int16(*v).has_value());
            return true;
        }
        case 'q': {
            const auto v = reader.uint16();
            if (!v) {
                return false;
            }
            require(writer.uint16(*v).has_value());
            return true;
        }
        case 'i': {
            const auto v = reader.int32();
            if (!v) {
                return false;
            }
            require(writer.int32(*v).has_value());
            return true;
        }
        case 'u': {
            const auto v = reader.uint32();
            if (!v) {
                return false;
            }
            require(writer.uint32(*v).has_value());
            return true;
        }
        case 'x': {
            const auto v = reader.int64();
            if (!v) {
                return false;
            }
            require(writer.int64(*v).has_value());
            return true;
        }
        case 't': {
            const auto v = reader.uint64();
            if (!v) {
                return false;
            }
            require(writer.uint64(*v).has_value());
            return true;
        }
        case 'd': {
            const auto v = reader.float64();
            if (!v) {
                return false;
            }
            require(writer.float64(*v).has_value());
            return true;
        }
        case 's': {
            const auto v = reader.string();
            if (!v) {
                return false;
            }
            require(writer.string(*v).has_value());
            return true;
        }
        case 'o': {
            const auto v = reader.object_path();
            if (!v) {
                return false;
            }
            require(writer.object_path(*v).has_value());
            return true;
        }
        case 'g': {
            const auto v = reader.signature();
            if (!v) {
                return false;
            }
            require(writer.signature(*v).has_value());
            return true;
        }
        case 'h': {
            const auto v = reader.unix_fd();
            if (!v) {
                return false;
            }
            require(writer.unix_fd(static_cast<int>(*v)).has_value());
            return true;
        }
        case 'a': {
            const std::string_view element = type.substr(1);
            if (element == "y") {
                const auto v = reader.bytes();
                if (!v) {
                    return false;
                }
                require(writer.bytes(*v).has_value());
                return true;
            }
            if (!reader.enter_array().has_value()) {
                return false;
            }
            require(writer.open_array(element).has_value());
            while (!reader.at_end()) {
                if (!copy_value(reader, writer, element)) {
                    return false;
                }
            }
            if (!reader.leave().has_value()) {
                return false;
            }
            require(writer.close().has_value());
            return true;
        }
        case '(': {
            if (!reader.enter_struct().has_value()) {
                return false;
            }
            require(writer.open_struct().has_value());
            std::string_view inner = type.substr(1, type.size() - 2);
            while (!inner.empty()) {
                const std::size_t len = dbus::single_type_length(inner);
                if (!copy_value(reader, writer, inner.substr(0, len))) {
                    return false;
                }
                inner.remove_prefix(len);
            }
            if (!reader.leave().has_value()) {
                return false;
            }
            require(writer.close().has_value());
            return true;
        }
        case '{': {
            if (!reader.enter_dict_entry().has_value()) {
                return false;
            }
            require(writer.open_dict_entry().has_value());
            if (!copy_value(reader, writer, type.substr(1, 1))) {
                return false;
            }
            if (!copy_value(reader, writer, type.substr(2, type.size() - 3))) {
                return false;
            }
            if (!reader.leave().has_value()) {
                return false;
            }
            require(writer.close().has_value());
            return true;
        }
        case 'v': {
            const auto vtype = reader.enter_variant();
            if (!vtype) {
                return false;
            }
            require(writer.open_variant(*vtype).has_value());
            if (!copy_value(reader, writer, *vtype)) {
                return false;
            }
            if (!reader.leave().has_value()) {
                return false;
            }
            require(writer.close().has_value());
            return true;
        }
        default:
            __builtin_trap();
    }
}

void compare_value(  // NOLINT(misc-no-recursion): depth <= kMaxDepth
    dbus::Reader& a, dbus::Reader& b, std::string_view type, std::span<const int> rebuilt_fds) {
    switch (type.front()) {
        case 'y':
            require(a.byte().value() == b.byte().value());
            return;
        case 'b':
            require(a.boolean().value() == b.boolean().value());
            return;
        case 'n':
            require(a.int16().value() == b.int16().value());
            return;
        case 'q':
            require(a.uint16().value() == b.uint16().value());
            return;
        case 'i':
            require(a.int32().value() == b.int32().value());
            return;
        case 'u':
            require(a.uint32().value() == b.uint32().value());
            return;
        case 'x':
            require(a.int64().value() == b.int64().value());
            return;
        case 't':
            require(a.uint64().value() == b.uint64().value());
            return;
        case 'd':
            require(std::bit_cast<std::uint64_t>(a.float64().value()) ==
                    std::bit_cast<std::uint64_t>(b.float64().value()));
            return;
        case 's':
            require(a.string().value() == b.string().value());
            return;
        case 'o':
            require(a.object_path().value() == b.object_path().value());
            return;
        case 'g':
            require(a.signature().value() == b.signature().value());
            return;
        case 'h': {
            const std::uint32_t orig_idx = a.unix_fd().value();
            const std::uint32_t new_idx = b.unix_fd().value();
            require(new_idx < rebuilt_fds.size());
            require(std::cmp_equal(rebuilt_fds[new_idx], orig_idx));
            return;
        }
        case 'a': {
            const std::string_view element = type.substr(1);
            if (element == "y") {
                const auto va = a.bytes().value();
                const auto vb = b.bytes().value();
                require(va.size() == vb.size());
                if (!va.empty()) {
                    require(std::memcmp(va.data(), vb.data(), va.size()) == 0);
                }
                return;
            }
            require(a.enter_array().has_value());
            require(b.enter_array().has_value());
            while (!a.at_end()) {
                require(!b.at_end());
                compare_value(a, b, element, rebuilt_fds);
            }
            require(b.at_end());
            require(a.leave().has_value());
            require(b.leave().has_value());
            return;
        }
        case '(': {
            require(a.enter_struct().has_value());
            require(b.enter_struct().has_value());
            std::string_view inner = type.substr(1, type.size() - 2);
            while (!inner.empty()) {
                const std::size_t len = dbus::single_type_length(inner);
                compare_value(a, b, inner.substr(0, len), rebuilt_fds);
                inner.remove_prefix(len);
            }
            require(a.leave().has_value());
            require(b.leave().has_value());
            return;
        }
        case '{': {
            require(a.enter_dict_entry().has_value());
            require(b.enter_dict_entry().has_value());
            compare_value(a, b, type.substr(1, 1), rebuilt_fds);
            compare_value(a, b, type.substr(2, type.size() - 3), rebuilt_fds);
            require(a.leave().has_value());
            require(b.leave().has_value());
            return;
        }
        case 'v': {
            const std::string_view ta = a.enter_variant().value();
            const std::string_view tb = b.enter_variant().value();
            require(ta == tb);
            compare_value(a, b, ta, rebuilt_fds);
            require(a.leave().has_value());
            require(b.leave().has_value());
            return;
        }
        default:
            __builtin_trap();
    }
}

void fuzz_header_scanner(std::span<const std::byte> raw,
                         const std::expected<dbus::wire::FramePrefix, dbus::Error>& frame,
                         const std::expected<std::uint32_t, dbus::Error>& header_fds) {
    if (!frame || raw.size() < frame->header_end) {
        return;
    }
    const std::span<const std::byte> fields =
        raw.subspan(dbus::kHeaderPrefixBytes, frame->fields_length);

    const auto check_chunked = [&](const auto& next_step) {
        dbus::wire::HeaderFdScanner scanner;
        scanner.start(frame->order, frame->fields_length);
        bool ok = true;
        std::size_t off = 0;
        std::size_t step_idx = 0;
        while (off < fields.size() && ok) {
            const std::size_t chunk = std::min(next_step(step_idx++), fields.size() - off);
            ok = scanner.feed(fields.subspan(off, chunk));
            off += chunk;
        }
        if (ok) {
            ok = scanner.done() && !scanner.failed();
        }
        require(ok == header_fds.has_value());
        if (ok) {
            require(scanner.unix_fds() == *header_fds);
        }
    };

    if (fields.size() <= 4096) {
        check_chunked([](std::size_t) { return std::size_t{1}; });
    }
    check_chunked([](std::size_t) { return std::size_t{7}; });
    check_chunked([raw](std::size_t i) {
        const auto b = std::to_integer<std::size_t>(raw[i % raw.size()]);
        return (b % 19U) + 1U;
    });
}

void fuzz_message(std::span<const std::byte> raw, std::size_t attached_fds,
                  const dbus::Limits& limits,
                  const std::expected<dbus::wire::FramePrefix, dbus::Error>& frame,
                  const std::expected<std::uint32_t, dbus::Error>& header_fds) {
    const auto sz = dbus::message_size(raw, limits);
    const auto view = dbus::parse_message(raw, attached_fds, limits);
    if (!view) {
        return;
    }
    require(frame.has_value() && frame->total_size == raw.size());
    require(header_fds.has_value() && *header_fds == view->header.unix_fds);
    require(sz.has_value() && *sz == raw.size());

    // Allow headroom for canonical header field order (up to 64 B) and repeated h indexes.
    dbus::Limits reencode_limits = limits;
    reencode_limits.max_message_bytes =
        std::min(dbus::kMaxMessageBytes, limits.max_message_bytes + 64);
    reencode_limits.max_array_bytes = std::min(dbus::kMaxArrayBytes, limits.max_array_bytes + 64);
    reencode_limits.max_fds = std::max(limits.max_fds, raw.size() / 4);

    dbus::Reader reader = view->reader(limits);
    dbus::Writer writer{reencode_limits};
    std::string_view sig = view->header.signature;
    bool body_ok = true;
    while (!sig.empty()) {
        const std::size_t len = dbus::single_type_length(sig);
        if (!copy_value(reader, writer, sig.substr(0, len))) {
            body_ok = false;
            break;
        }
        sig.remove_prefix(len);
    }
    if (body_ok && !reader.finish().has_value()) {
        body_ok = false;
    }

    const bool validated = dbus::validate_body(*view, limits).has_value();
    require(body_ok == validated);
    if (!body_ok) {
        return;
    }

    require(writer.finish().has_value());
    require(writer.body_signature() == view->header.signature);

    dbus::Header out_header = view->header;
    out_header.unix_fds = 0;
    const auto rebuilt = dbus::build_message(out_header, writer, reencode_limits);
    require(rebuilt.has_value());

    const auto reparsed = dbus::parse_message(rebuilt->bytes, rebuilt->fds.size(), reencode_limits);
    require(reparsed.has_value());
    require(reparsed->header.type == view->header.type);
    require(reparsed->header.flags == view->header.flags);
    require(reparsed->header.serial == view->header.serial);
    require(reparsed->header.reply_serial == view->header.reply_serial);
    require(reparsed->header.path == view->header.path);
    require(reparsed->header.interface == view->header.interface);
    require(reparsed->header.member == view->header.member);
    require(reparsed->header.error_name == view->header.error_name);
    require(reparsed->header.destination == view->header.destination);
    require(reparsed->header.sender == view->header.sender);
    require(reparsed->header.signature == view->header.signature);

    dbus::Reader ra = view->reader(limits);
    dbus::Reader rb = reparsed->reader(reencode_limits);
    std::string_view check_sig = view->header.signature;
    while (!check_sig.empty()) {
        const std::size_t len = dbus::single_type_length(check_sig);
        compare_value(ra, rb, check_sig.substr(0, len), rebuilt->fds);
        check_sig.remove_prefix(len);
    }
    require(ra.finish().has_value());
    require(rb.finish().has_value());
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> raw = std::as_bytes(std::span<const std::uint8_t>{data, size});

    if (size <= 300) {
        const std::string_view text{reinterpret_cast<const char*>(data), size};  // NOLINT
        const bool valid_sig = dbus::validate_signature(text).has_value();
        const bool valid_single = dbus::validate_single_type(text).has_value();
        static_cast<void>(valid_sig);
        static_cast<void>(valid_single);
        static_cast<void>(dbus::is_object_path(text));
        static_cast<void>(dbus::is_interface_name(text));
        static_cast<void>(dbus::is_error_name(text));
        static_cast<void>(dbus::is_member_name(text));
        static_cast<void>(dbus::is_bus_name(text));
    }

    const auto frame = dbus::wire::frame_prefix(raw);
    const auto header_fds = dbus::wire::header_unix_fds(raw);
    fuzz_header_scanner(raw, frame, header_fds);

    const dbus::Limits defaults{};
    fuzz_message(raw, 0, defaults, frame, header_fds);
    fuzz_message(raw, defaults.max_fds, defaults, frame, header_fds);

    const dbus::Limits tight{.max_message_bytes = 256, .max_array_bytes = 64, .max_fds = 2};
    fuzz_message(raw, 2, tight, frame, header_fds);
    return 0;
}
