#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/signature.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace {

namespace dbus = nordend::platform::dbus;
namespace fs = std::filesystem;

std::vector<std::byte> to_bytes(std::initializer_list<std::uint8_t> raw) {
    std::vector<std::byte> out;
    out.reserve(raw.size());
    for (const std::uint8_t b : raw) {
        out.push_back(static_cast<std::byte>(b));
    }
    return out;
}

std::vector<std::byte> read_file_bytes(const fs::path& path) {
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    REQUIRE(file.is_open());
    const std::streamsize size = file.tellg();
    REQUIRE(size >= 0);
    file.seekg(0);
    std::vector<std::byte> out(static_cast<std::size_t>(size));
    if (size > 0) {
        file.read(reinterpret_cast<char*>(out.data()), size);  // NOLINT
        REQUIRE(file.good());
    }
    return out;
}

void write_u32_le(std::vector<std::byte>& buf, std::size_t offset, std::uint32_t value) {
    buf[offset] = static_cast<std::byte>(value & 0xFFU);
    buf[offset + 1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    buf[offset + 2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    buf[offset + 3] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

// Hand-calculated wire vector: METHOD_CALL org.freedesktop.DBus.Hello (serial 1, little endian).
std::vector<std::byte> hand_hello_le() {
    return to_bytes({
        // Fixed header (12 B): 'l', METHOD_CALL(1), flags(0), version(1), body_len(0), serial(1)
        0x6c,
        0x01,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        // Header fields array length = 109 (0x6d)
        0x6d,
        0x00,
        0x00,
        0x00,
        // Field 1: PATH = "/org/freedesktop/DBus" (len 21 = 0x15)
        0x01,
        0x01,
        0x6f,
        0x00,
        0x15,
        0x00,
        0x00,
        0x00,
        0x2f,
        0x6f,
        0x72,
        0x67,
        0x2f,
        0x66,
        0x72,
        0x65,
        0x65,
        0x64,
        0x65,
        0x73,
        0x6b,
        0x74,
        0x6f,
        0x70,
        0x2f,
        0x44,
        0x42,
        0x75,
        0x73,
        0x00,
        0x00,
        0x00,
        // Field 2: INTERFACE = "org.freedesktop.DBus" (len 20 = 0x14)
        0x02,
        0x01,
        0x73,
        0x00,
        0x14,
        0x00,
        0x00,
        0x00,
        0x6f,
        0x72,
        0x67,
        0x2e,
        0x66,
        0x72,
        0x65,
        0x65,
        0x64,
        0x65,
        0x73,
        0x6b,
        0x74,
        0x6f,
        0x70,
        0x2e,
        0x44,
        0x42,
        0x75,
        0x73,
        0x00,
        0x00,
        0x00,
        0x00,
        // Field 3: MEMBER = "Hello" (len 5)
        0x03,
        0x01,
        0x73,
        0x00,
        0x05,
        0x00,
        0x00,
        0x00,
        0x48,
        0x65,
        0x6c,
        0x6c,
        0x6f,
        0x00,
        0x00,
        0x00,
        // Field 6: DESTINATION = "org.freedesktop.DBus" (len 20 = 0x14)
        0x06,
        0x01,
        0x73,
        0x00,
        0x14,
        0x00,
        0x00,
        0x00,
        0x6f,
        0x72,
        0x67,
        0x2e,
        0x66,
        0x72,
        0x65,
        0x65,
        0x64,
        0x65,
        0x73,
        0x6b,
        0x74,
        0x6f,
        0x70,
        0x2e,
        0x44,
        0x42,
        0x75,
        0x73,
        0x00,
        // 3 bytes of 8-byte header alignment padding (125 -> 128)
        0x00,
        0x00,
        0x00,
    });
}

// Hand-calculated wire vector: METHOD_CALL Hello in big endian ('B').
std::vector<std::byte> hand_hello_be() {
    return to_bytes({
        0x42, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x6d, 0x01, 0x01, 0x6f, 0x00, 0x00, 0x00, 0x00, 0x15, 0x2f, 0x6f, 0x72, 0x67, 0x2f, 0x66,
        0x72, 0x65, 0x65, 0x64, 0x65, 0x73, 0x6b, 0x74, 0x6f, 0x70, 0x2f, 0x44, 0x42, 0x75, 0x73,
        0x00, 0x00, 0x00, 0x02, 0x01, 0x73, 0x00, 0x00, 0x00, 0x00, 0x14, 0x6f, 0x72, 0x67, 0x2e,
        0x66, 0x72, 0x65, 0x65, 0x64, 0x65, 0x73, 0x6b, 0x74, 0x6f, 0x70, 0x2e, 0x44, 0x42, 0x75,
        0x73, 0x00, 0x00, 0x00, 0x00, 0x03, 0x01, 0x73, 0x00, 0x00, 0x00, 0x00, 0x05, 0x48, 0x65,
        0x6c, 0x6c, 0x6f, 0x00, 0x00, 0x00, 0x06, 0x01, 0x73, 0x00, 0x00, 0x00, 0x00, 0x14, 0x6f,
        0x72, 0x67, 0x2e, 0x66, 0x72, 0x65, 0x65, 0x64, 0x65, 0x73, 0x6b, 0x74, 0x6f, 0x70, 0x2e,
        0x44, 0x42, 0x75, 0x73, 0x00, 0x00, 0x00, 0x00,
    });
}

// Hand-calculated wire vector: METHOD_RETURN with body s = ":1.42" (little endian).
std::vector<std::byte> hand_reply_string() {
    return to_bytes({
        // 'l', METHOD_RETURN(2), flags(0), version(1), body_len(10), serial(2), fields_len(63)
        0x6c,
        0x02,
        0x00,
        0x01,
        0x0a,
        0x00,
        0x00,
        0x00,
        0x02,
        0x00,
        0x00,
        0x00,
        0x3f,
        0x00,
        0x00,
        0x00,
        // REPLY_SERIAL = 1
        0x05,
        0x01,
        0x75,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        // DESTINATION = ":1.42"
        0x06,
        0x01,
        0x73,
        0x00,
        0x05,
        0x00,
        0x00,
        0x00,
        0x3a,
        0x31,
        0x2e,
        0x34,
        0x32,
        0x00,
        0x00,
        0x00,
        // SENDER = "org.freedesktop.DBus"
        0x07,
        0x01,
        0x73,
        0x00,
        0x14,
        0x00,
        0x00,
        0x00,
        0x6f,
        0x72,
        0x67,
        0x2e,
        0x66,
        0x72,
        0x65,
        0x65,
        0x64,
        0x65,
        0x73,
        0x6b,
        0x74,
        0x6f,
        0x70,
        0x2e,
        0x44,
        0x42,
        0x75,
        0x73,
        0x00,
        0x00,
        0x00,
        0x00,
        // SIGNATURE = "s" (ends at offset 79 = 0x4f, then 1 byte header pad -> 80)
        0x08,
        0x01,
        0x67,
        0x00,
        0x01,
        0x73,
        0x00,
        0x00,
        // Body: string ":1.42"
        0x05,
        0x00,
        0x00,
        0x00,
        0x3a,
        0x31,
        0x2e,
        0x34,
        0x32,
        0x00,
    });
}

// Hand-calculated wire vector: SIGNAL with body a{sv} = {"ok": true, "n": uint32(7)} in big endian.
std::vector<std::byte> hand_signal_dict_be() {
    return to_bytes({
        // 'B', SIGNAL(4), flags(0), version(1), body_len(40 = 0x28), serial(9), fields_len(59=0x3b)
        0x42,
        0x04,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x28,
        0x00,
        0x00,
        0x00,
        0x09,
        0x00,
        0x00,
        0x00,
        0x3b,
        // PATH = "/" (offset 16..26, pad 6 -> 32)
        0x01,
        0x01,
        0x6f,
        0x00,
        0x00,
        0x00,
        0x00,
        0x01,
        0x2f,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // INTERFACE = "a.b" (offset 32..44, pad 4 -> 48)
        0x02,
        0x01,
        0x73,
        0x00,
        0x00,
        0x00,
        0x00,
        0x03,
        0x61,
        0x2e,
        0x62,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // MEMBER = "Sig" (offset 48..60, pad 4 -> 64)
        0x03,
        0x01,
        0x73,
        0x00,
        0x00,
        0x00,
        0x00,
        0x03,
        0x53,
        0x69,
        0x67,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // SIGNATURE = "a{sv}" (offset 64..75, then 5 bytes header alignment pad -> 80)
        0x08,
        0x01,
        0x67,
        0x00,
        0x05,
        0x61,
        0x7b,
        0x73,
        0x76,
        0x7d,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        // Body starts at offset 80:
        // a{sv}: array length = 32 (0x20), followed by 4 bytes of 8-byte alignment padding
        0x00,
        0x00,
        0x00,
        0x20,
        0x00,
        0x00,
        0x00,
        0x00,
        // Entry 1 (body offset 8..24): key "ok", variant "b" = 1
        // 8..12: len 2; 12..15: "ok\0"; 15..18: sig 1,'b',0; 18..20: pad 2; 20..24: 1
        0x00,
        0x00,
        0x00,
        0x02,
        0x6f,
        0x6b,
        0x00,
        0x01,
        0x62,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x01,
        // Entry 2 (body offset 24..40): key "n", variant "u" = 7
        // 24..28: len 1; 28..30: "n\0"; 30..33: sig 1,'u',0; 33..36: pad 3; 36..40: 7
        0x00,
        0x00,
        0x00,
        0x01,
        0x6e,
        0x00,
        0x01,
        0x75,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x07,
    });
}

}  // namespace

TEST_CASE("dbus: hand-calculated wire vectors") {
    SUBCASE("Hello method call (little endian) parses and matches build_message byte for byte") {
        const std::vector<std::byte> raw = hand_hello_le();
        const auto sz = dbus::message_size(raw);
        REQUIRE(sz.has_value());
        CHECK(*sz == raw.size());

        const auto parsed = dbus::parse_message(raw);
        REQUIRE(parsed.has_value());
        CHECK(parsed->order == std::endian::little);
        CHECK(parsed->header.type == dbus::MessageType::method_call);
        CHECK(parsed->header.flags == 0);
        CHECK(parsed->header.serial == 1);
        CHECK(parsed->header.path == "/org/freedesktop/DBus");
        CHECK(parsed->header.interface == "org.freedesktop.DBus");
        CHECK(parsed->header.member == "Hello");
        CHECK(parsed->header.destination == "org.freedesktop.DBus");
        CHECK(parsed->header.signature.empty());
        CHECK(parsed->body.empty());
        CHECK(dbus::validate_body(*parsed).has_value());

        dbus::Header h{};
        h.type = dbus::MessageType::method_call;
        h.serial = 1;
        h.path = "/org/freedesktop/DBus";
        h.interface = "org.freedesktop.DBus";
        h.member = "Hello";
        h.destination = "org.freedesktop.DBus";
        const auto built = dbus::build_message(h);
        REQUIRE(built.has_value());
        CHECK(std::ranges::equal(built->bytes, raw));
        CHECK(built->fds.empty());
    }

    SUBCASE("Hello method call in big endian") {
        const std::vector<std::byte> raw = hand_hello_be();
        const auto sz = dbus::message_size(std::span{raw}.first(dbus::kHeaderPrefixBytes));
        REQUIRE(sz.has_value());
        CHECK(*sz == raw.size());

        const auto parsed = dbus::parse_message(raw);
        REQUIRE(parsed.has_value());
        CHECK(parsed->order == std::endian::big);
        CHECK(parsed->header.serial == 1);
        CHECK(parsed->header.path == "/org/freedesktop/DBus");
        CHECK(parsed->header.member == "Hello");
    }

    SUBCASE("method return with string matches build_message byte for byte") {
        const std::vector<std::byte> raw = hand_reply_string();
        const auto parsed = dbus::parse_message(raw);
        REQUIRE(parsed.has_value());
        CHECK(parsed->header.type == dbus::MessageType::method_return);
        CHECK(parsed->header.serial == 2);
        CHECK(parsed->header.reply_serial == 1);
        CHECK(parsed->header.destination == ":1.42");
        CHECK(parsed->header.sender == "org.freedesktop.DBus");
        CHECK(parsed->header.signature == "s");

        dbus::Reader reader = parsed->reader();
        const auto name = reader.string();
        REQUIRE(name.has_value());
        CHECK(*name == ":1.42");
        CHECK(reader.finish().has_value());

        dbus::Writer body;
        REQUIRE(body.string(":1.42").has_value());
        dbus::Header h{};
        h.type = dbus::MessageType::method_return;
        h.serial = 2;
        h.reply_serial = 1;
        h.destination = ":1.42";
        h.sender = "org.freedesktop.DBus";
        const auto built = dbus::build_message(h, body);
        REQUIRE(built.has_value());
        CHECK(std::ranges::equal(built->bytes, raw));
    }

    SUBCASE("big-endian signal with a{sv}") {
        const std::vector<std::byte> raw = hand_signal_dict_be();

        const auto parsed = dbus::parse_message(raw);
        REQUIRE(parsed.has_value());
        CHECK(parsed->order == std::endian::big);
        CHECK(parsed->header.type == dbus::MessageType::signal);
        CHECK(parsed->header.serial == 9);
        CHECK(parsed->header.path == "/");
        CHECK(parsed->header.interface == "a.b");
        CHECK(parsed->header.member == "Sig");
        CHECK(parsed->header.signature == "a{sv}");

        dbus::Reader reader = parsed->reader();
        REQUIRE(reader.enter_array().has_value());

        REQUIRE(!reader.at_end());
        REQUIRE(reader.enter_dict_entry().has_value());
        CHECK(reader.string().value() == "ok");
        CHECK(reader.enter_variant().value() == "b");
        CHECK(reader.boolean().value() == true);
        REQUIRE(reader.leave().has_value());
        REQUIRE(reader.leave().has_value());

        REQUIRE(!reader.at_end());
        REQUIRE(reader.enter_dict_entry().has_value());
        CHECK(reader.string().value() == "n");
        CHECK(reader.enter_variant().value() == "u");
        CHECK(reader.uint32().value() == 7U);
        REQUIRE(reader.leave().has_value());
        REQUIRE(reader.leave().has_value());

        CHECK(reader.at_end());
        REQUIRE(reader.leave().has_value());
        CHECK(reader.finish().has_value());
    }
}

TEST_CASE("dbus: signature validation") {
    CHECK(dbus::validate_signature("").has_value());
    CHECK(!dbus::validate_single_type("").has_value());
    CHECK(dbus::validate_signature("ybnqiuxtdsoghv").has_value());
    CHECK(!dbus::validate_single_type("ii").has_value());
    CHECK(dbus::validate_single_type("a{oa{sa{sv}}}").has_value());
    CHECK(dbus::validate_single_type("((iu)(s))").has_value());
    CHECK(dbus::validate_signature(std::string(255, 'y')).has_value());
    CHECK(!dbus::validate_signature(std::string(256, 'y')).has_value());

    // Invalid types and structure
    CHECK(!dbus::validate_signature("z").has_value());
    CHECK(!dbus::validate_signature("r").has_value());
    CHECK(!dbus::validate_signature("e").has_value());
    CHECK(!dbus::validate_signature("()").has_value());
    CHECK(!dbus::validate_signature("(i").has_value());
    CHECK(!dbus::validate_signature("i)").has_value());
    CHECK(!dbus::validate_signature("a").has_value());
    CHECK(!dbus::validate_signature("{si}").has_value());
    CHECK(!dbus::validate_signature("a{}").has_value());
    CHECK(!dbus::validate_signature("a{s}").has_value());
    CHECK(!dbus::validate_signature("a{ss").has_value());
    CHECK(!dbus::validate_signature("a{ssi}").has_value());
    CHECK(!dbus::validate_signature("a{vs}").has_value());
    CHECK(!dbus::validate_signature("a{(i)s}").has_value());
    CHECK(!dbus::validate_signature("a{ays}").has_value());
    CHECK(!dbus::validate_signature("a{s{si}}").has_value());

    // Nesting depth limits: 32 arrays, 32 structs, 32+32 combined
    CHECK(dbus::validate_single_type(std::string(32, 'a') + "i").has_value());
    CHECK(!dbus::validate_single_type(std::string(33, 'a') + "i").has_value());
    CHECK(
        dbus::validate_single_type(std::string(32, '(') + "i" + std::string(32, ')')).has_value());
    CHECK(
        !dbus::validate_single_type(std::string(33, '(') + "i" + std::string(33, ')')).has_value());
    CHECK(dbus::validate_single_type(std::string(32, 'a') + std::string(32, '(') + "i" +
                                     std::string(32, ')'))
              .has_value());

    std::string dict32;
    for (int i = 0; i < 32; ++i) {
        dict32 += "a{s";
    }
    dict32.push_back('i');
    dict32.append(32, '}');
    CHECK(dbus::validate_single_type(dict32).has_value());

    std::string dict33 = "a{s" + dict32 + "}";
    CHECK(!dbus::validate_single_type(dict33).has_value());

    CHECK(dbus::single_type_length("a{sv}u") == 5);
    CHECK(dbus::single_type_length("aa(iu)s") == 6);
    CHECK(dbus::alignment('y') == 1);
    CHECK(dbus::alignment('n') == 2);
    CHECK(dbus::alignment('u') == 4);
    CHECK(dbus::alignment('x') == 8);
    CHECK(dbus::alignment('(') == 8);
    CHECK(dbus::alignment('{') == 8);
    CHECK(dbus::alignment('v') == 1);
}

TEST_CASE("dbus: valid names") {
    // Object paths (no 255-byte limit per spec)
    CHECK(dbus::is_object_path("/"));
    CHECK(dbus::is_object_path("/org/freedesktop/DBus"));
    CHECK(dbus::is_object_path("/0/a_1/Z"));
    CHECK(dbus::is_object_path("/" + std::string(400, 'a')));
    CHECK(!dbus::is_object_path(""));
    CHECK(!dbus::is_object_path("org/freedesktop"));
    CHECK(!dbus::is_object_path("/a/"));
    CHECK(!dbus::is_object_path("//"));
    CHECK(!dbus::is_object_path("/a//b"));
    CHECK(!dbus::is_object_path("/a-b"));
    CHECK(!dbus::is_object_path("/a.b"));

    // Interface & error names
    CHECK(dbus::is_interface_name("org.freedesktop.DBus"));
    CHECK(dbus::is_interface_name("_a._0"));
    CHECK(dbus::is_error_name("org.freedesktop.DBus.Error.Failed"));
    CHECK(dbus::is_interface_name("a." + std::string(253, 'b')));
    CHECK(!dbus::is_interface_name("a." + std::string(254, 'b')));
    CHECK(!dbus::is_interface_name(""));
    CHECK(!dbus::is_interface_name("single"));
    CHECK(!dbus::is_interface_name(".a.b"));
    CHECK(!dbus::is_interface_name("a.b."));
    CHECK(!dbus::is_interface_name("a..b"));
    CHECK(!dbus::is_interface_name("1a.b"));
    CHECK(!dbus::is_interface_name("a.1b"));
    CHECK(!dbus::is_interface_name("a.b-c"));

    // Member names
    CHECK(dbus::is_member_name("Hello"));
    CHECK(dbus::is_member_name("_m0"));
    CHECK(dbus::is_member_name(std::string(255, 'a')));
    CHECK(!dbus::is_member_name(std::string(256, 'a')));
    CHECK(!dbus::is_member_name(""));
    CHECK(!dbus::is_member_name("0bad"));
    CHECK(!dbus::is_member_name("a.b"));
    CHECK(!dbus::is_member_name("a-b"));

    // Bus names (unique and well-known)
    CHECK(dbus::is_bus_name(":1.42"));
    CHECK(dbus::is_bus_name(":0.0"));
    CHECK(dbus::is_bus_name(":a-b.1_2"));
    CHECK(dbus::is_bus_name("org.freedesktop.UDisks2"));
    CHECK(dbus::is_bus_name("my-app.service_1"));
    CHECK(dbus::is_bus_name("a." + std::string(253, 'b')));
    CHECK(!dbus::is_bus_name("a." + std::string(254, 'b')));
    CHECK(!dbus::is_bus_name(""));
    CHECK(!dbus::is_bus_name(":"));
    CHECK(!dbus::is_bus_name(":1"));
    CHECK(!dbus::is_bus_name(":.1"));
    CHECK(!dbus::is_bus_name(":1."));
    CHECK(!dbus::is_bus_name("single"));
    CHECK(!dbus::is_bus_name("1a.b"));
    CHECK(!dbus::is_bus_name("a.1b"));
    CHECK(!dbus::is_bus_name(".a.b"));
    CHECK(!dbus::is_bus_name("a..b"));
}

TEST_CASE("dbus: round-trip writer to reader for all types and containers") {
    dbus::Writer w;
    REQUIRE(w.byte(0xFE).has_value());
    REQUIRE(w.boolean(false).has_value());
    REQUIRE(w.boolean(true).has_value());
    REQUIRE(w.int16(std::numeric_limits<std::int16_t>::min()).has_value());
    REQUIRE(w.uint16(std::numeric_limits<std::uint16_t>::max()).has_value());
    REQUIRE(w.int32(std::numeric_limits<std::int32_t>::min()).has_value());
    REQUIRE(w.uint32(std::numeric_limits<std::uint32_t>::max()).has_value());
    REQUIRE(w.int64(std::numeric_limits<std::int64_t>::min()).has_value());
    REQUIRE(w.uint64(std::numeric_limits<std::uint64_t>::max()).has_value());
    REQUIRE(w.float64(-0.0).has_value());
    REQUIRE(w.float64(std::numeric_limits<double>::quiet_NaN()).has_value());
    REQUIRE(w.string("zażółć gęślą jaźń \xF0\x9F\x9A\x80").has_value());
    REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/nvme0n1p1").has_value());
    REQUIRE(w.signature("a{oa{sa{sv}}}").has_value());
    REQUIRE(w.unix_fd(7).has_value());
    REQUIRE(w.unix_fd(11).has_value());

    const std::array<std::byte, 4> payload{std::byte{0x00}, std::byte{0x11}, std::byte{0x22},
                                           std::byte{0xFF}};
    REQUIRE(w.bytes(payload).has_value());

    // Empty 8-byte aligned struct array (must include 4-byte alignment pad, length == 0)
    REQUIRE(w.open_array("(ii)").has_value());
    REQUIRE(w.close().has_value());

    // Array of (iy) with 2 elements: length must exclude trailing padding after last element
    REQUIRE(w.open_array("(iy)").has_value());
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.int32(10).has_value());
    REQUIRE(w.byte(1).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.int32(20).has_value());
    REQUIRE(w.byte(2).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());

    // Nested dict: a{oa{sa{sv}}} with variant inside variant
    REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.object_path("/obj").has_value());
    REQUIRE(w.open_array("{sa{sv}}").has_value());
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("org.example.Iface").has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("nested").has_value());
    REQUIRE(w.open_variant("v").has_value());
    REQUIRE(w.open_variant("(us)").has_value());
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.uint32(42).has_value());
    REQUIRE(w.string("deep").has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());

    // Top-level untyped struct
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.string("s").has_value());
    REQUIRE(w.uint64(999).has_value());
    REQUIRE(w.close().has_value());

    REQUIRE(w.finish().has_value());
    CHECK(w.body_signature() ==
          "ybbnqiuxtd"
          "dsogh"
          "h"
          "ay"
          "a(ii)"
          "a(iy)"
          "a{oa{sa{sv}}}"
          "(st)");
    REQUIRE(w.fds().size() == 2);
    CHECK(w.fds()[0] == 7);
    CHECK(w.fds()[1] == 11);

    dbus::Header h{};
    h.type = dbus::MessageType::method_call;
    h.flags = dbus::kNoAutoStart;
    h.serial = 42;
    h.path = "/test";
    h.interface = "org.example.Test";
    h.member = "RoundTrip";
    h.destination = "org.example.Dest";

    const auto msg = dbus::build_message(h, w);
    REQUIRE(msg.has_value());
    REQUIRE(msg->fds.size() == 2);

    const auto view = dbus::parse_message(msg->bytes, msg->fds.size());
    REQUIRE(view.has_value());
    CHECK(view->header.flags == dbus::kNoAutoStart);
    CHECK(view->header.serial == 42);
    CHECK(view->header.unix_fds == 2);
    CHECK(view->header.signature == w.body_signature());

    dbus::Reader r = view->reader();
    CHECK(r.byte().value() == 0xFE);
    CHECK(r.boolean().value() == false);
    CHECK(r.boolean().value() == true);
    CHECK(r.int16().value() == std::numeric_limits<std::int16_t>::min());
    CHECK(r.uint16().value() == std::numeric_limits<std::uint16_t>::max());
    CHECK(r.int32().value() == std::numeric_limits<std::int32_t>::min());
    CHECK(r.uint32().value() == std::numeric_limits<std::uint32_t>::max());
    CHECK(r.int64().value() == std::numeric_limits<std::int64_t>::min());
    CHECK(r.uint64().value() == std::numeric_limits<std::uint64_t>::max());
    CHECK(std::bit_cast<std::uint64_t>(r.float64().value()) == std::bit_cast<std::uint64_t>(-0.0));
    CHECK(std::isnan(r.float64().value()));
    CHECK(r.string().value() == "zażółć gęślą jaźń \xF0\x9F\x9A\x80");
    CHECK(r.object_path().value() == "/org/freedesktop/UDisks2/block_devices/nvme0n1p1");
    CHECK(r.signature().value() == "a{oa{sa{sv}}}");
    CHECK(r.unix_fd().value() == 0U);
    CHECK(r.unix_fd().value() == 1U);

    const auto got_bytes = r.bytes();
    REQUIRE(got_bytes.has_value());
    REQUIRE(got_bytes->size() == payload.size());
    CHECK(std::memcmp(got_bytes->data(), payload.data(), payload.size()) == 0);

    REQUIRE(r.enter_array().has_value());
    CHECK(r.at_end());
    REQUIRE(r.leave().has_value());

    REQUIRE(r.enter_array().has_value());
    REQUIRE(r.enter_struct().has_value());
    CHECK(r.int32().value() == 10);
    CHECK(r.byte().value() == 1);
    REQUIRE(r.leave().has_value());
    REQUIRE(r.enter_struct().has_value());
    CHECK(r.int32().value() == 20);
    CHECK(r.byte().value() == 2);
    REQUIRE(r.leave().has_value());
    CHECK(r.at_end());
    REQUIRE(r.leave().has_value());

    REQUIRE(r.enter_array().has_value());
    REQUIRE(r.enter_dict_entry().has_value());
    CHECK(r.object_path().value() == "/obj");
    REQUIRE(r.enter_array().has_value());
    REQUIRE(r.enter_dict_entry().has_value());
    CHECK(r.string().value() == "org.example.Iface");
    REQUIRE(r.enter_array().has_value());
    REQUIRE(r.enter_dict_entry().has_value());
    CHECK(r.string().value() == "nested");
    CHECK(r.enter_variant().value() == "v");
    CHECK(r.enter_variant().value() == "(us)");
    REQUIRE(r.enter_struct().has_value());
    CHECK(r.uint32().value() == 42U);
    CHECK(r.string().value() == "deep");
    for (int i = 0; i < 9; ++i) {
        REQUIRE(r.leave().has_value());
    }

    REQUIRE(r.enter_struct().has_value());
    CHECK(r.string().value() == "s");
    CHECK(r.uint64().value() == 999U);
    REQUIRE(r.leave().has_value());

    CHECK(r.finish().has_value());
    CHECK(dbus::validate_body(*view).has_value());
}

TEST_CASE("dbus: rejection rules for untrusted bytes") {
    SUBCASE("non-zero padding in body and header") {
        // y (1 B) + 3 B pad + u (4 B)
        std::vector<std::byte> body = to_bytes({0x01, 0x00, 0x01, 0x00, 0x05, 0x00, 0x00, 0x00});
        dbus::Reader r{body, "yu", std::endian::little, 0};
        REQUIRE(r.byte().has_value());
        CHECK(!r.uint32().has_value());

        // Non-zero padding before empty 8-byte aligned array a(ii)
        std::vector<std::byte> arr = to_bytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01});
        dbus::Reader ra{arr, "a(ii)", std::endian::little, 0};
        CHECK(!ra.enter_array().has_value());

        // Non-zero header alignment padding
        std::vector<std::byte> hello = hand_hello_le();
        hello.back() = std::byte{0x01};
        CHECK(!dbus::parse_message(hello).has_value());
    }

    SUBCASE("boolean other than 0 or 1") {
        const std::vector<std::byte> bad_bool = to_bytes({0x02, 0x00, 0x00, 0x00});
        dbus::Reader r{bad_bool, "b", std::endian::little, 0};
        CHECK(!r.boolean().has_value());

        // Also rejected when skipping an array of booleans
        const std::vector<std::byte> bad_arr =
            to_bytes({0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00});
        dbus::Reader ra{bad_arr, "ab", std::endian::little, 0};
        CHECK(!ra.skip().has_value());
    }

    SUBCASE("invalid UTF-8, interior NUL and missing trailing NUL") {
        const auto check_bad_string = [](std::initializer_list<std::uint8_t> content,
                                         std::uint8_t terminator = 0x00) {
            std::vector<std::byte> buf(4 + content.size() + 1, std::byte{0});
            write_u32_le(buf, 0, static_cast<std::uint32_t>(content.size()));
            std::size_t at = 4;
            for (const std::uint8_t c : content) {
                buf[at++] = static_cast<std::byte>(c);
            }
            buf[at] = static_cast<std::byte>(terminator);
            dbus::Reader r{buf, "s", std::endian::little, 0};
            CHECK(!r.string().has_value());
        };

        check_bad_string({0x61, 0x00, 0x62});        // interior NUL
        check_bad_string({0x61, 0x62}, 0x21);        // missing ending NUL
        check_bad_string({0xC0, 0xAF});              // overlong 2-byte
        check_bad_string({0xE0, 0x80, 0xAF});        // overlong 3-byte
        check_bad_string({0xF0, 0x80, 0x80, 0xAF});  // overlong 4-byte
        check_bad_string({0xED, 0xA0, 0x80});        // UTF-16 surrogate U+D800
        check_bad_string({0xF4, 0x90, 0x80, 0x80});  // above U+10FFFF
        check_bad_string({0x80});                    // stray continuation byte
        check_bad_string({0xE2, 0x82});              // truncated 3-byte sequence
        check_bad_string({0xF0, 0x9F, 0x9A});        // truncated 4-byte sequence
    }

    SUBCASE("invalid object path and signature on the wire") {
        const std::vector<std::byte> bad_path =
            to_bytes({0x04, 0x00, 0x00, 0x00, '/', 'a', '/', 'b', 0x00});
        // Correct length for "/a/b" would be fine; try "/a//" (len 4)
        std::vector<std::byte> bad_path2 = bad_path;
        bad_path2[7] = static_cast<std::byte>('/');
        dbus::Reader rp{bad_path2, "o", std::endian::little, 0};
        CHECK(!rp.object_path().has_value());

        // Missing NUL on signature
        const std::vector<std::byte> no_nul_sig = to_bytes({0x01, 'i', 0x01});
        dbus::Reader rs{no_nul_sig, "g", std::endian::little, 0};
        CHECK(!rs.signature().has_value());

        // Variant with empty signature or two types
        const std::vector<std::byte> empty_var = to_bytes({0x00, 0x00});
        dbus::Reader rv1{empty_var, "v", std::endian::little, 0};
        CHECK(!rv1.enter_variant().has_value());

        const std::vector<std::byte> two_var = to_bytes({0x02, 'y', 'y', 0x00, 0x01, 0x02});
        dbus::Reader rv2{two_var, "v", std::endian::little, 0};
        CHECK(!rv2.enter_variant().has_value());
    }

    SUBCASE("variant nesting depth limit (64 ok, 65 rejected)") {
        const auto build_variants = [](int depth) {
            std::vector<std::byte> out;
            out.reserve((static_cast<std::size_t>(depth) * 3) + 1);
            for (int i = 0; i < depth - 1; ++i) {
                out.push_back(std::byte{1});
                out.push_back(static_cast<std::byte>('v'));
                out.push_back(std::byte{0});
            }
            out.push_back(std::byte{1});
            out.push_back(static_cast<std::byte>('y'));
            out.push_back(std::byte{0});
            out.push_back(std::byte{0x42});
            return out;
        };

        const std::vector<std::byte> ok64 = build_variants(64);
        dbus::Reader r64{ok64, "v", std::endian::little, 0};
        CHECK(r64.skip().has_value());
        CHECK(r64.finish().has_value());

        const std::vector<std::byte> bad65 = build_variants(65);
        dbus::Reader r65{bad65, "v", std::endian::little, 0};
        CHECK(!r65.skip().has_value());
    }

    SUBCASE("array length bounds, element multiple, and limits") {
        // Fixed element size mismatch: au with 5 bytes
        const std::vector<std::byte> bad_mult = to_bytes({0x05, 0x00, 0x00, 0x00, 1, 2, 3, 4, 5});
        dbus::Reader rm{bad_mult, "au", std::endian::little, 0};
        CHECK(!rm.enter_array().has_value());

        // Array length exceeds limits.max_array_bytes
        const std::vector<std::byte> over_limit =
            to_bytes({0x08, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0});
        const dbus::Limits small{.max_message_bytes = 64, .max_array_bytes = 4, .max_fds = 1};
        dbus::Reader rl{over_limit, "au", std::endian::little, 0, small};
        CHECK(!rl.enter_array().has_value());

        // Array length overflow / past end of buffer
        const std::vector<std::byte> huge = to_bytes({0xFF, 0xFF, 0xFF, 0xFF});
        dbus::Reader rh{huge, "ay", std::endian::little, 0};
        CHECK(!rh.enter_array().has_value());

        // Trailing bytes after body value
        const std::vector<std::byte> trailing = to_bytes({0x01, 0x00});
        dbus::Reader rt{trailing, "y", std::endian::little, 0};
        REQUIRE(rt.byte().has_value());
        CHECK(!rt.finish().has_value());
    }

    SUBCASE("unix fd index out of range") {
        const std::vector<std::byte> idx1 = to_bytes({0x01, 0x00, 0x00, 0x00});
        dbus::Reader r0{idx1, "h", std::endian::little, 0};
        CHECK(!r0.unix_fd().has_value());

        dbus::Reader rf1{idx1, "h", std::endian::little, 1};
        CHECK(!rf1.unix_fd().has_value());

        dbus::Reader r2{idx1, "h", std::endian::little, 2};
        CHECK(r2.unix_fd().value() == 1U);
        CHECK(r2.finish().has_value());

        // Rejected when skipping ah too
        const std::vector<std::byte> arr_h =
            to_bytes({0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00});
        dbus::Reader rah{arr_h, "ah", std::endian::little, 1};
        CHECK(!rah.skip().has_value());
    }
}

TEST_CASE("dbus: header validation, unknown fields, and length overflows") {
    SUBCASE("message_size rejects bad prefix and overflows before reading body") {
        CHECK(!dbus::message_size(to_bytes({0x6c, 0x01, 0x00})).has_value());

        auto bad_endian = hand_hello_le();
        bad_endian[0] = static_cast<std::byte>('x');
        CHECK(!dbus::message_size(bad_endian).has_value());

        auto bad_type0 = hand_hello_le();
        bad_type0[1] = std::byte{0};
        CHECK(!dbus::message_size(bad_type0).has_value());

        auto bad_type5 = hand_hello_le();
        bad_type5[1] = std::byte{5};
        CHECK(!dbus::message_size(bad_type5).has_value());

        auto bad_ver = hand_hello_le();
        bad_ver[3] = std::byte{2};
        CHECK(!dbus::message_size(bad_ver).has_value());

        auto zero_serial = hand_hello_le();
        write_u32_le(zero_serial, 8, 0);
        CHECK(!dbus::message_size(zero_serial).has_value());

        // Length overflow: fields_len + body_len wraps 32-bit
        std::vector<std::byte> overflow(16, std::byte{0});
        overflow[0] = static_cast<std::byte>('l');
        overflow[1] = std::byte{1};
        overflow[3] = std::byte{1};
        write_u32_le(overflow, 4, 0xFFFFFFFFU);
        write_u32_le(overflow, 8, 1U);
        write_u32_le(overflow, 12, 0xFFFFFFFFU);
        CHECK(!dbus::message_size(overflow).has_value());

        // Respects custom message limit from prefix alone
        const dbus::Limits tiny{.max_message_bytes = 64, .max_array_bytes = 64, .max_fds = 1};
        const std::vector<std::byte> hello = hand_hello_le();
        CHECK(!dbus::message_size(std::span{hello}.first(16), tiny).has_value());
    }

    SUBCASE("truncated message and extra bytes after body") {
        std::vector<std::byte> raw = hand_reply_string();
        std::vector<std::byte> short_msg(raw.begin(), raw.end() - 1);
        CHECK(!dbus::parse_message(short_msg).has_value());

        raw.push_back(std::byte{0});
        CHECK(!dbus::parse_message(raw).has_value());
    }

    SUBCASE("required header fields per message type") {
        const auto check_build_fails = [](dbus::Header h) {
            h.serial = 1;
            CHECK(!dbus::build_message(h).has_value());
        };

        // METHOD_CALL requires PATH and MEMBER
        dbus::Header call{};
        call.type = dbus::MessageType::method_call;
        call.path = "/";
        check_build_fails(call);  // missing member

        call = {};
        call.type = dbus::MessageType::method_call;
        call.member = "Ping";
        check_build_fails(call);  // missing path

        // METHOD_RETURN requires REPLY_SERIAL
        dbus::Header ret{};
        ret.type = dbus::MessageType::method_return;
        check_build_fails(ret);

        // ERROR requires ERROR_NAME and REPLY_SERIAL
        dbus::Header err{};
        err.type = dbus::MessageType::error;
        err.error_name = "org.example.Err";
        check_build_fails(err);  // missing reply_serial

        err = {};
        err.type = dbus::MessageType::error;
        err.reply_serial = 1;
        check_build_fails(err);  // missing error_name

        // SIGNAL requires PATH, INTERFACE, MEMBER
        dbus::Header sig{};
        sig.type = dbus::MessageType::signal;
        sig.path = "/";
        sig.member = "Changed";
        check_build_fails(sig);  // missing interface
    }

    SUBCASE("header field code 0, duplicate field, wrong field type, reply_serial 0") {
        // Helper: craft minimal valid header with custom field array bytes
        const auto craft = [](std::uint8_t type, std::vector<std::byte> fields) {
            std::vector<std::byte> out(16, std::byte{0});
            out[0] = static_cast<std::byte>('l');
            out[1] = static_cast<std::byte>(type);
            out[3] = std::byte{1};
            write_u32_le(out, 8, 1);
            write_u32_le(out, 12, static_cast<std::uint32_t>(fields.size()));
            out.insert(out.end(), fields.begin(), fields.end());
            while (out.size() % 8 != 0) {
                out.push_back(std::byte{0});
            }
            return out;
        };

        // Field code 0 (INVALID)
        const auto invalid_code =
            craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 'u', 0x00,
                               0x01, 0x00, 0x00, 0x00}));
        CHECK(!dbus::parse_message(invalid_code).has_value());

        // Duplicate REPLY_SERIAL
        const auto dup_field = craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x01, 0x00, 0x00, 0x00,
                                                  0x05, 0x01, 'u', 0x00, 0x02, 0x00, 0x00, 0x00}));
        CHECK(!dbus::parse_message(dup_field).has_value());

        // Wrong type for REPLY_SERIAL (string instead of u)
        const auto wrong_type =
            craft(2, to_bytes({0x05, 0x01, 's', 0x00, 0x01, 0x00, 0x00, 0x00, 'a', 0x00}));
        CHECK(!dbus::parse_message(wrong_type).has_value());

        // REPLY_SERIAL == 0
        const auto zero_reply = craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x00, 0x00, 0x00, 0x00}));
        CHECK(!dbus::parse_message(zero_reply).has_value());

        // Unknown header field (code 99, valid uint32) is accepted and ignored
        const auto unknown_ok = craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x01, 0x00, 0x00, 0x00,
                                                   99, 0x01, 'u', 0x00, 0x2a, 0x00, 0x00, 0x00}));
        const auto parsed = dbus::parse_message(unknown_ok);
        REQUIRE(parsed.has_value());
        CHECK(parsed->header.reply_serial == 1);

        // Unknown header field with malformed value (boolean == 2) is rejected
        const auto unknown_bad = craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x01, 0x00, 0x00, 0x00,
                                                    99, 0x01, 'b', 0x00, 0x02, 0x00, 0x00, 0x00}));
        CHECK(!dbus::parse_message(unknown_bad).has_value());

        // UNIX_FDS > attached_fds or > limits.max_fds rejected
        const auto has_2_fds = craft(2, to_bytes({0x05, 0x01, 'u', 0x00, 0x01, 0x00, 0x00, 0x00,
                                                  0x09, 0x01, 'u', 0x00, 0x02, 0x00, 0x00, 0x00}));
        CHECK(!dbus::parse_message(has_2_fds, 1).has_value());
        CHECK(dbus::parse_message(has_2_fds, 2).has_value());
        const dbus::Limits one_fd{.max_fds = 1};
        CHECK(!dbus::parse_message(has_2_fds, 2, one_fd).has_value());
    }

    SUBCASE("body without signature and signature with empty body") {
        // Add 4 bytes of body to Hello (no SIGNATURE header field)
        std::vector<std::byte> no_sig = hand_hello_le();
        write_u32_le(no_sig, 4, 4);
        no_sig.insert(no_sig.end(), 4, std::byte{0});
        CHECK(!dbus::parse_message(no_sig).has_value());

        // Set body_length = 0 on reply_string (which has SIGNATURE = "s")
        std::vector<std::byte> empty_body = hand_reply_string();
        empty_body.resize(80);
        write_u32_le(empty_body, 4, 0);
        CHECK(!dbus::parse_message(empty_body).has_value());
    }
}

TEST_CASE("dbus: writer rejects malformed values and misuse") {
    {
        dbus::Writer w;
        CHECK(!w.string(std::string_view{"a\0b", 3}).has_value());
        CHECK(!w.finish().has_value());
    }
    {
        dbus::Writer w;
        CHECK(!w.object_path("/bad/").has_value());
    }
    {
        dbus::Writer w;
        CHECK(!w.signature("()").has_value());
    }
    {
        dbus::Writer w;
        CHECK(!w.unix_fd(-1).has_value());
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_struct().has_value());
        CHECK(!w.close().has_value());  // empty struct forbidden
    }
    {
        dbus::Writer w;
        CHECK(!w.open_dict_entry().has_value());  // outside array
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_array("u").has_value());
        CHECK(!w.string("wrong").has_value());
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("u").has_value());
        CHECK(!w.close().has_value());  // variant missing value
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("u").has_value());
        REQUIRE(w.uint32(1).has_value());
        CHECK(!w.uint32(2).has_value());  // variant already full
    }
    {
        const dbus::Limits small{.max_message_bytes = 16, .max_array_bytes = 8, .max_fds = 1};
        dbus::Writer w{small};
        REQUIRE(w.unix_fd(3).has_value());
        CHECK(!w.unix_fd(4).has_value());  // exceeds max_fds
    }
}

TEST_CASE("dbus: seed corpus parses and validates") {
    const fs::path corpus = fs::path{NORDEND_TEST_DATA} / "dbus";
    REQUIRE(fs::exists(corpus));

    std::size_t count = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(corpus)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        ++count;
        const std::vector<std::byte> raw = read_file_bytes(entry.path());
        const auto sz = dbus::message_size(raw);
        REQUIRE(sz.has_value());
        CHECK(*sz == raw.size());

        const dbus::Limits limits{};
        const auto view = dbus::parse_message(raw, limits.max_fds, limits);
        REQUIRE(view.has_value());
        CHECK(dbus::validate_body(*view, limits).has_value());
    }
    CHECK(count >= 10);
}

TEST_CASE("dbus: big-endian numeric values, booleans and fds") {
    // Verify every decoded basic value in the big-endian seed message.
    const std::vector<std::byte> raw =
        read_file_bytes(fs::path{NORDEND_TEST_DATA} / "dbus" / "all_basics_be.bin");
    const auto view = dbus::parse_message(raw);
    REQUIRE(view.has_value());
    CHECK(view->order == std::endian::big);

    dbus::Reader r = view->reader();
    CHECK(r.byte().value() == 0xAB);
    CHECK(r.boolean().value() == true);
    CHECK(r.int16().value() == -1234);
    CHECK(r.uint16().value() == 56789U);
    CHECK(r.int32().value() == -100000);
    CHECK(r.uint32().value() == 3000000000U);
    CHECK(r.int64().value() == -9000000000000LL);
    CHECK(r.uint64().value() == 18000000000000000000ULL);
    CHECK(std::bit_cast<std::uint64_t>(r.float64().value()) ==
          std::bit_cast<std::uint64_t>(3.141592653589793));
    CHECK(r.string().value() == "zażółć gęślą jaźń \xE2\x98\x83");
    CHECK(r.object_path().value() == "/a/b_2/c");
    CHECK(r.signature().value() == "a{sv}(iu)");
    CHECK(r.finish().has_value());

    // Little-endian 1 (01 00 00 00) is 0x01000000 in big endian: invalid bool and out-of-range h.
    const std::vector<std::byte> le_one = to_bytes({0x01, 0x00, 0x00, 0x00});
    dbus::Reader bad_be_bool{le_one, "b", std::endian::big, 0};
    CHECK(!bad_be_bool.boolean().has_value());

    dbus::Reader bad_be_fd{le_one, "h", std::endian::big, 2};
    CHECK(!bad_be_fd.unix_fd().has_value());

    const std::vector<std::byte> be_one = to_bytes({0x00, 0x00, 0x00, 0x01});
    dbus::Reader ok_be_fd{be_one, "h", std::endian::big, 2};
    CHECK(ok_be_fd.unix_fd().value() == 1U);
    CHECK(ok_be_fd.finish().has_value());
}

TEST_CASE("dbus: limits, signature boundaries, aliasing and max depth round-trip") {
    SUBCASE("Reader enforces max_message_bytes and max_fds directly") {
        const std::vector<std::byte> buf(32, std::byte{0});
        const dbus::Limits tight{.max_message_bytes = 16, .max_array_bytes = 16, .max_fds = 1};
        dbus::Reader over_size{buf, "y", std::endian::little, 0, tight};
        CHECK(!over_size.byte().has_value());
        CHECK(!over_size.finish().has_value());

        const std::vector<std::byte> fd_buf = to_bytes({0x00, 0x00, 0x00, 0x00});
        dbus::Reader over_fds{fd_buf, "h", std::endian::little, 2, tight};
        CHECK(!over_fds.unix_fd().has_value());
    }

    SUBCASE("Writer enforces max_array_bytes while writing before close") {
        const dbus::Limits lim{.max_message_bytes = 1024, .max_array_bytes = 8, .max_fds = 1};
        dbus::Writer w{lim};
        REQUIRE(w.open_array("u").has_value());
        REQUIRE(w.uint32(1).has_value());
        REQUIRE(w.uint32(2).has_value());
        CHECK(!w.uint32(3).has_value());  // fails immediately on the 12th byte
        CHECK(w.data().size() <= 12);

        // max_array_bytes == 0 allows an empty 8-byte aligned array but rejects any element
        const dbus::Limits zero_arr{.max_message_bytes = 64, .max_array_bytes = 0, .max_fds = 1};
        dbus::Writer w_empty{zero_arr};
        REQUIRE(w_empty.open_array("(ii)").has_value());
        CHECK(w_empty.close().has_value());
        CHECK(w_empty.finish().has_value());

        dbus::Writer w_nonempty{zero_arr};
        REQUIRE(w_nonempty.open_array("y").has_value());
        CHECK(!w_nonempty.byte(1).has_value());
    }

    SUBCASE("Writer open_struct requires room for a non-empty struct in 255-byte signature") {
        dbus::Writer ok;
        for (int i = 0; i < 252; ++i) {
            REQUIRE(ok.byte(0).has_value());
        }
        REQUIRE(ok.open_struct().has_value());
        REQUIRE(ok.byte(1).has_value());
        REQUIRE(ok.close().has_value());
        CHECK(ok.body_signature().size() == 255);
        CHECK(ok.finish().has_value());

        dbus::Writer too_long;
        for (int i = 0; i < 253; ++i) {
            REQUIRE(too_long.byte(0).has_value());
        }
        CHECK(!too_long.open_struct().has_value());
    }

    SUBCASE("Writer handles element or variant type aliasing body_signature") {
        dbus::Writer w;
        REQUIRE(w.byte(1).has_value());
        // Alias body_signature() ("y") while signature_ grows and potentially reallocates
        REQUIRE(w.open_array(w.body_signature()).has_value());
        REQUIRE(w.byte(2).has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_variant(w.body_signature().substr(0, 1)).has_value());
        REQUIRE(w.byte(3).has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.finish().has_value());
        CHECK(w.body_signature() == "yayv");
    }

    SUBCASE("maximum 32 arrays + 32 structs (depth 64) round-trip both ways") {
        // 32 arrays outside, 32 structs inside
        dbus::Writer w1;
        std::string elem = std::string(31, 'a') + std::string(32, '(') + 'y' + std::string(32, ')');
        for (int i = 0; i < 32; ++i) {
            REQUIRE(w1.open_array(elem).has_value());
            if (!elem.empty() && elem.front() == 'a') {
                elem.erase(elem.begin());
            }
        }
        for (int i = 0; i < 32; ++i) {
            REQUIRE(w1.open_struct().has_value());
        }
        REQUIRE(w1.byte(0x77).has_value());
        for (int i = 0; i < 64; ++i) {
            REQUIRE(w1.close().has_value());
        }
        REQUIRE(w1.finish().has_value());

        dbus::Reader r1{w1.data(), w1.body_signature(), std::endian::little, 0};
        for (int i = 0; i < 32; ++i) {
            REQUIRE(r1.enter_array().has_value());
        }
        for (int i = 0; i < 32; ++i) {
            REQUIRE(r1.enter_struct().has_value());
        }
        CHECK(r1.byte().value() == 0x77);
        for (int i = 0; i < 64; ++i) {
            REQUIRE(r1.leave().has_value());
        }
        CHECK(r1.finish().has_value());

        // 32 structs outside (untyped), 32 arrays inside
        dbus::Writer w2;
        for (int i = 0; i < 32; ++i) {
            REQUIRE(w2.open_struct().has_value());
        }
        std::string arr_elem = std::string(31, 'a') + 'y';
        for (int i = 0; i < 32; ++i) {
            REQUIRE(w2.open_array(arr_elem).has_value());
            if (arr_elem.size() > 1) {
                arr_elem.erase(arr_elem.begin());
            }
        }
        REQUIRE(w2.byte(0x55).has_value());
        for (int i = 0; i < 64; ++i) {
            REQUIRE(w2.close().has_value());
        }
        REQUIRE(w2.finish().has_value());

        dbus::Reader r2{w2.data(), w2.body_signature(), std::endian::little, 0};
        CHECK(r2.skip().has_value());
        CHECK(r2.finish().has_value());
    }

    SUBCASE("build_message rejects mismatched header signature, unix_fds and message type") {
        dbus::Writer body;
        REQUIRE(body.uint32(1).has_value());
        REQUIRE(body.unix_fd(5).has_value());

        dbus::Header h{};
        h.type = dbus::MessageType::method_call;
        h.serial = 1;
        h.path = "/";
        h.member = "Call";

        h.signature = "s";  // mismatch with "uh"
        CHECK(!dbus::build_message(h, body).has_value());

        h.signature = "uh";
        h.unix_fds = 2;  // mismatch with 1 fd
        CHECK(!dbus::build_message(h, body).has_value());

        h.unix_fds = 1;
        CHECK(dbus::build_message(h, body).has_value());

        h.type = static_cast<dbus::MessageType>(99);
        CHECK(!dbus::build_message(h, body).has_value());
    }
}
