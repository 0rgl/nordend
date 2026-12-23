// Unit and private-bus tests for dbus::ObjectServer, MethodReply, Introspectable, Peer, and
// RequestName (0.17.0 PR 6).
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

namespace dbus = nordend::platform::dbus;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

int count_open_fds() {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    while (const dirent* entry = ::readdir(dir)) {
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    ::closedir(dir);
    return count;
}

struct CapturedReply {
    dbus::MessageType type{dbus::MessageType::method_return};
    std::uint32_t reply_serial{0};
    std::string destination;
    std::string error_name;
    std::string signature;
    std::vector<std::byte> body;
};

dbus::ObjectServer::SendFn capture_into(std::vector<CapturedReply>& replies) {
    return [&replies](const dbus::Header& header,
                      const dbus::Writer* body) -> std::expected<std::uint32_t, dbus::Error> {
        CapturedReply item;
        item.type = header.type;
        item.reply_serial = header.reply_serial;
        item.destination = std::string{header.destination};
        item.error_name = std::string{header.error_name};
        if (body != nullptr) {
            item.signature = std::string{body->body_signature()};
            item.body.assign(body->data().begin(), body->data().end());
        }
        replies.push_back(std::move(item));
        return static_cast<std::uint32_t>(replies.size());
    };
}

dbus::ReceivedMessage make_call(std::uint32_t serial, std::string_view path,
                                std::string_view interface, std::string_view member,
                                const dbus::Writer* body = nullptr, std::uint8_t flags = 0,
                                std::string_view sender = ":1.99") {
    dbus::Header hdr{};
    hdr.type = dbus::MessageType::method_call;
    hdr.flags = flags;
    hdr.serial = serial;
    hdr.path = path;
    hdr.interface = interface;
    hdr.member = member;
    hdr.sender = sender;

    auto built = body != nullptr ? dbus::build_message(hdr, *body) : dbus::build_message(hdr);
    REQUIRE(built.has_value());

    dbus::ReceivedMessage msg;
    msg.bytes.assign(built->bytes.begin(), built->bytes.end());
    auto parsed = dbus::parse_message(msg.bytes);
    REQUIRE(parsed.has_value());
    msg.view = *parsed;
    return msg;
}

std::string reply_string(const CapturedReply& reply) {
    REQUIRE(reply.signature == "s");
    dbus::Reader reader{reply.body, reply.signature, std::endian::little, 0};
    const auto text = reader.string();
    REQUIRE(text.has_value());
    REQUIRE(reader.finish().has_value());
    return std::string{*text};
}

}  // namespace

TEST_CASE("dbus export: dispatch errors, signature checks, and NO_REPLY_EXPECTED") {
    std::vector<CapturedReply> replies;
    dbus::ObjectServer server{capture_into(replies)};

    dbus::InterfaceSpec iface{
        .name = "org.example.Echo",
        .methods =
            {
                dbus::MethodSpec{
                    .name = "Say",
                    .in_args = {{.name = "text", .signature = "s"}},
                    .out_args = {{.name = "out", .signature = "s"}},
                    .handler =
                        [](const dbus::ReceivedMessage& msg, dbus::MethodReply reply) {
                            dbus::Reader reader = msg.reader();
                            const auto text = reader.string();
                            REQUIRE(text.has_value());
                            dbus::Writer body;
                            REQUIRE(
                                body.string(std::string{"echo:"} + std::string{*text}).has_value());
                            CHECK(reply.reply(body).has_value());
                        },
                },
            },
    };
    REQUIRE(server.add_interface("/org/example/Object", std::move(iface)).has_value());

    SUBCASE("unknown object") {
        server.dispatch(make_call(10, "/org/example/Missing", "org.example.Echo", "Say"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 10);
        CHECK(replies[0].destination == ":1.99");
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.UnknownObject");
    }

    SUBCASE("unknown interface") {
        server.dispatch(make_call(11, "/org/example/Object", "org.example.Other", "Say"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 11);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.UnknownInterface");
    }

    SUBCASE("unknown method") {
        server.dispatch(make_call(12, "/org/example/Object", "org.example.Echo", "Nope"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 12);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.UnknownMethod");
    }

    SUBCASE("wrong signature") {
        dbus::Writer body;
        REQUIRE(body.uint32(42).has_value());
        server.dispatch(make_call(13, "/org/example/Object", "org.example.Echo", "Say", &body));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 13);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.InvalidArgs");
    }

    SUBCASE("valid call with and without interface name") {
        dbus::Writer body;
        REQUIRE(body.string("hello").has_value());
        server.dispatch(make_call(14, "/org/example/Object", "org.example.Echo", "Say", &body));
        server.dispatch(make_call(15, "/org/example/Object", "", "Say", &body));
        REQUIRE(replies.size() == 2);
        CHECK(replies[0].type == dbus::MessageType::method_return);
        CHECK(replies[0].reply_serial == 14);
        CHECK(reply_string(replies[0]) == "echo:hello");
        CHECK(replies[1].type == dbus::MessageType::method_return);
        CHECK(replies[1].reply_serial == 15);
        CHECK(reply_string(replies[1]) == "echo:hello");
    }

    SUBCASE("NO_REPLY_EXPECTED suppresses both returns and errors") {
        dbus::Writer body;
        REQUIRE(body.string("quiet").has_value());
        server.dispatch(make_call(16, "/org/example/Object", "org.example.Echo", "Say", &body,
                                  dbus::kNoReplyExpected));
        server.dispatch(make_call(17, "/org/example/Missing", "org.example.Echo", "Say", nullptr,
                                  dbus::kNoReplyExpected));
        server.dispatch(make_call(18, "/org/example/Object", "org.example.Echo", "Say", nullptr,
                                  dbus::kNoReplyExpected));
        CHECK(replies.empty());
    }

    SUBCASE("malformed body is rejected with InvalidArgs") {
        dbus::ReceivedMessage bad = make_call(19, "/org/example/Object", "org.example.Echo", "Say");
        bad.view.header.signature = "s";
        // Truncated string body (only 2 bytes where a 4-byte length is required).
        static constexpr std::array<std::byte, 2> kShort{std::byte{0x01}, std::byte{0x00}};
        bad.view.body = kShort;
        server.dispatch(bad);
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 19);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.InvalidArgs");
    }

    SUBCASE("empty interface disambiguates by signature across interfaces on the same path") {
        dbus::InterfaceSpec second{
            .name = "org.example.EchoNum",
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "Say",
                        .in_args = {{.name = "n", .signature = "u"}},
                        .out_args = {{.name = "out", .signature = "s"}},
                        .handler =
                            [](const dbus::ReceivedMessage& msg, dbus::MethodReply reply) {
                                dbus::Reader reader = msg.reader();
                                const auto n = reader.uint32();
                                REQUIRE(n.has_value());
                                dbus::Writer body;
                                REQUIRE(body.string("num:" + std::to_string(*n)).has_value());
                                CHECK(reply.reply(body).has_value());
                            },
                    },
                },
        };
        REQUIRE(server.add_interface("/org/example/Object", std::move(second)).has_value());

        dbus::Writer num_body;
        REQUIRE(num_body.uint32(7U).has_value());
        server.dispatch(make_call(119, "/org/example/Object", "", "Say", &num_body));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::method_return);
        CHECK(replies[0].reply_serial == 119);
        CHECK(reply_string(replies[0]) == "num:7");
    }
}

TEST_CASE("dbus export: deferred reply, double reply, dropped reply, and self-removal") {
    std::vector<CapturedReply> replies;
    auto server = std::make_unique<dbus::ObjectServer>(capture_into(replies));
    dbus::MethodReply held;

    dbus::InterfaceSpec iface{
        .name = "org.example.Async",
        .methods =
            {
                dbus::MethodSpec{
                    .name = "Defer",
                    .in_args = {},
                    .out_args = {{.name = "value", .signature = "s"}},
                    .handler = [&held](const dbus::ReceivedMessage& /*msg*/,
                                       dbus::MethodReply reply) { held = std::move(reply); },
                },
                dbus::MethodSpec{
                    .name = "Drop",
                    .in_args = {},
                    .out_args = {},
                    .handler = [](const dbus::ReceivedMessage& /*msg*/,
                                  dbus::MethodReply reply) { CHECK_FALSE(reply.answered()); },
                },
                dbus::MethodSpec{
                    .name = "SelfRemove",
                    .in_args = {},
                    .out_args = {},
                    .handler =
                        [&server](const dbus::ReceivedMessage& /*msg*/, dbus::MethodReply reply) {
                            CHECK(server->remove_object("/org/example/Async"));
                            CHECK(reply.reply().has_value());
                        },
                },
            },
    };
    REQUIRE(server->add_interface("/org/example/Async", std::move(iface)).has_value());

    SUBCASE("deferred reply answered once; second attempt rejected") {
        server->dispatch(make_call(20, "/org/example/Async", "org.example.Async", "Defer"));
        CHECK(replies.empty());
        CHECK_FALSE(held.answered());

        dbus::Writer body;
        REQUIRE(body.string("later").has_value());
        CHECK(held.reply(body).has_value());
        CHECK(held.answered());
        CHECK_FALSE(held.reply(body).has_value());
        CHECK_FALSE(held.error("org.freedesktop.DBus.Error.Failed", "twice").has_value());

        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::method_return);
        CHECK(replies[0].reply_serial == 20);
        CHECK(reply_string(replies[0]) == "later");
    }

    SUBCASE("dropped reply sends Failed error") {
        server->dispatch(make_call(21, "/org/example/Async", "org.example.Async", "Drop"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 21);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.Failed");
    }

    SUBCASE("overwriting an unanswered MethodReply sends Failed for the replaced call") {
        server->dispatch(make_call(210, "/org/example/Async", "org.example.Async", "Defer"));
        CHECK(replies.empty());
        // A second Defer overwrites `held`, abandoning serial 210.
        server->dispatch(make_call(211, "/org/example/Async", "org.example.Async", "Defer"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::error);
        CHECK(replies[0].reply_serial == 210);
        CHECK(replies[0].error_name == "org.freedesktop.DBus.Error.Failed");

        dbus::Writer body;
        REQUIRE(body.string("second").has_value());
        CHECK(held.reply(body).has_value());
        REQUIRE(replies.size() == 2);
        CHECK(replies[1].type == dbus::MessageType::method_return);
        CHECK(replies[1].reply_serial == 211);
        CHECK(reply_string(replies[1]) == "second");
    }

    SUBCASE("dropped reply after server destruction sends nothing") {
        server->dispatch(make_call(22, "/org/example/Async", "org.example.Async", "Defer"));
        CHECK(replies.empty());
        server.reset();
        held = dbus::MethodReply{};
        CHECK(replies.empty());
    }

    SUBCASE("handler may unregister its own object safely") {
        server->dispatch(make_call(23, "/org/example/Async", "org.example.Async", "SelfRemove"));
        REQUIRE(replies.size() == 1);
        CHECK(replies[0].type == dbus::MessageType::method_return);
        CHECK(replies[0].reply_serial == 23);

        server->dispatch(make_call(24, "/org/example/Async", "org.example.Async", "SelfRemove"));
        REQUIRE(replies.size() == 2);
        CHECK(replies[1].type == dbus::MessageType::error);
        CHECK(replies[1].error_name == "org.freedesktop.DBus.Error.UnknownObject");
    }
}

TEST_CASE("dbus export: Introspectable, Peer, XML escaping, and registration validation") {
    std::vector<CapturedReply> replies;
    dbus::ObjectServer server{capture_into(replies)};
    server.set_machine_id("0123456789abcdef0123456789abcdef");

    CHECK(dbus::ObjectServer::escape_xml("a&b<c>d\"e'f") == "a&amp;b&lt;c&gt;d&quot;e&apos;f");

    // Validation of add_interface inputs.
    CHECK_FALSE(server.add_interface("not/a/path", {.name = "org.example.A", .methods = {}}));
    CHECK_FALSE(server.add_interface("/a", {.name = "bad", .methods = {}}));
    CHECK_FALSE(server.add_interface("/a", {.name = "org.freedesktop.DBus.Peer", .methods = {}}));
    CHECK_FALSE(
        server.add_interface("/a", {.name = "org.freedesktop.DBus.Introspectable", .methods = {}}));
    CHECK_FALSE(server.add_interface(
        "/a", {.name = "org.example.A",
               .methods = {dbus::MethodSpec{
                   .name = "M",
                   .in_args = {{.name = "x", .signature = "not_a_sig"}},
                   .out_args = {},
                   .handler = [](const dbus::ReceivedMessage&, dbus::MethodReply) {},
               }}}));
    // Control characters and NUL in argument names are rejected at registration time.
    CHECK_FALSE(server.add_interface(
        "/a", {.name = "org.example.A",
               .methods = {dbus::MethodSpec{
                   .name = "M",
                   .in_args = {{.name = "bad\nname", .signature = "s"}},
                   .out_args = {},
                   .handler = [](const dbus::ReceivedMessage&, dbus::MethodReply) {},
               }}}));
    CHECK_FALSE(server.add_interface(
        "/a", {.name = "org.example.A",
               .methods = {dbus::MethodSpec{
                   .name = "M",
                   .in_args = {},
                   .out_args = {{.name = std::string{"a\0b", 3}, .signature = "s"}},
                   .handler = [](const dbus::ReceivedMessage&, dbus::MethodReply) {},
               }}}));

    dbus::InterfaceSpec iface{
        .name = "org.example.Service",
        .methods =
            {
                dbus::MethodSpec{
                    .name = "Run",
                    .in_args = {{.name = "input", .signature = "as"}},
                    .out_args = {{.name = "code", .signature = "u"}},
                    .handler =
                        [](const dbus::ReceivedMessage&, dbus::MethodReply reply) {
                            [[maybe_unused]] const auto sent = reply.reply();
                        },
                },
            },
    };
    REQUIRE(server.add_interface("/org/example/Portal", std::move(iface)).has_value());
    REQUIRE(
        server
            .add_interface("/org/example/Portal/req/1", {.name = "org.example.Req", .methods = {}})
            .has_value());

    // Duplicate registration on same path/interface is rejected.
    CHECK_FALSE(server.add_interface("/org/example/Portal",
                                     {.name = "org.example.Service", .methods = {}}));

    // Peer.Ping
    server.dispatch(make_call(30, "/anywhere", "org.freedesktop.DBus.Peer", "Ping"));
    REQUIRE(replies.size() == 1);
    CHECK(replies[0].type == dbus::MessageType::method_return);
    CHECK(replies[0].reply_serial == 30);
    CHECK(replies[0].signature.empty());

    // Peer.Ping with bad args
    dbus::Writer extra;
    REQUIRE(extra.string("x").has_value());
    server.dispatch(make_call(31, "/anywhere", "org.freedesktop.DBus.Peer", "Ping", &extra));
    REQUIRE(replies.size() == 2);
    CHECK(replies[1].type == dbus::MessageType::error);
    CHECK(replies[1].error_name == "org.freedesktop.DBus.Error.InvalidArgs");

    // Peer.GetMachineId
    server.dispatch(make_call(32, "/anywhere", "org.freedesktop.DBus.Peer", "GetMachineId"));
    REQUIRE(replies.size() == 3);
    CHECK(replies[2].type == dbus::MessageType::method_return);
    CHECK(reply_string(replies[2]) == "0123456789abcdef0123456789abcdef");

    // Introspect at root, ancestor, object, and unknown path
    server.dispatch(make_call(33, "/", "org.freedesktop.DBus.Introspectable", "Introspect"));
    server.dispatch(make_call(34, "/org", "org.freedesktop.DBus.Introspectable", "Introspect"));
    server.dispatch(
        make_call(35, "/org/example/Portal", "org.freedesktop.DBus.Introspectable", "Introspect"));
    server.dispatch(
        make_call(36, "/org/other", "org.freedesktop.DBus.Introspectable", "Introspect"));

    REQUIRE(replies.size() == 7);
    const std::string root_xml = reply_string(replies[3]);
    CHECK(root_xml.find("<!DOCTYPE node") != std::string::npos);
    CHECK(root_xml.find("<node name=\"org\"/>") != std::string::npos);

    const std::string org_xml = reply_string(replies[4]);
    CHECK(org_xml.find("<node name=\"example\"/>") != std::string::npos);

    const std::string portal_xml = reply_string(replies[5]);
    CHECK(portal_xml.find("<interface name=\"org.example.Service\">") != std::string::npos);
    CHECK(portal_xml.find("<method name=\"Run\">") != std::string::npos);
    CHECK(portal_xml.find("<arg name=\"input\" type=\"as\" direction=\"in\"/>") !=
          std::string::npos);
    CHECK(portal_xml.find("<arg name=\"code\" type=\"u\" direction=\"out\"/>") !=
          std::string::npos);
    CHECK(portal_xml.find("<node name=\"req\"/>") != std::string::npos);

    CHECK(replies[6].type == dbus::MessageType::error);
    CHECK(replies[6].error_name == "org.freedesktop.DBus.Error.UnknownObject");

    // Server limits are respected when encoding Introspect replies.
    std::vector<CapturedReply> tight_replies;
    const dbus::Limits tight{.max_message_bytes = 256, .max_array_bytes = 128, .max_fds = 1};
    dbus::ObjectServer tight_server{capture_into(tight_replies), tight};
    tight_server.dispatch(make_call(40, "/", "org.freedesktop.DBus.Introspectable", "Introspect"));
    REQUIRE(tight_replies.size() == 1);
    CHECK(tight_replies[0].type == dbus::MessageType::error);
    CHECK(tight_replies[0].error_name == "org.freedesktop.DBus.Error.Failed");
}

TEST_CASE("dbus export: RequestName with DO_NOT_QUEUE on private bus and no fd leaks") {
    const int fds_before = count_open_fds();
    {
        TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const dbus::Address address{
            .kind = dbus::AddressKind::unix_path,
            .target = socket.string(),
            .guid = {},
        };
        auto first = dbus::Connection::connect(address);
        auto second = dbus::Connection::connect(address);
        REQUIRE(first.has_value());
        REQUIRE(second.has_value());

        const auto deadline = dbus::Connection::Clock::now() + 5s;
        const auto owned = dbus::request_name(**first, "org.example.NordendExportTest",
                                              dbus::kRequestNameDoNotQueue, deadline);
        REQUIRE(owned.has_value());
        CHECK(*owned == dbus::RequestNameReply::primary_owner);
        CHECK(dbus::is_name_acquired(*owned));

        const auto again = dbus::request_name(**first, "org.example.NordendExportTest",
                                              dbus::kRequestNameDoNotQueue, deadline);
        REQUIRE(again.has_value());
        CHECK(*again == dbus::RequestNameReply::already_owner);
        CHECK(dbus::is_name_acquired(*again));

        const auto taken = dbus::request_name(**second, "org.example.NordendExportTest",
                                              dbus::kRequestNameDoNotQueue, deadline);
        REQUIRE(taken.has_value());
        CHECK(*taken == dbus::RequestNameReply::exists);
        CHECK_FALSE(dbus::is_name_acquired(*taken));

        // Invalid well-known name rejected locally before sending.
        CHECK_FALSE(dbus::request_name(**first, ":1.42", dbus::kRequestNameDoNotQueue, deadline));
        CHECK_FALSE(
            dbus::request_name(**first, "not_valid", dbus::kRequestNameDoNotQueue, deadline));
    }
    const int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before);
    }
}
