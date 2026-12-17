#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/auth.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
using nordend::core::EventLoop;
using nordend::platform::DbusLoop;
using nordend::test::PrivateBus;
using nordend::test::TempDir;

namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";

// musl's CMSG_NXTHDR compares a pointer difference with a size.
cmsghdr* next_cmsg_header(msghdr* message, cmsghdr* header) noexcept {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
    return CMSG_NXTHDR(message, header);
#pragma GCC diagnostic pop
}

std::array<dbus::UniqueFd, 2> make_socketpair() {
    std::array<int, 2> sv{-1, -1};
    const int type =
        static_cast<int>(static_cast<unsigned>(SOCK_STREAM) | static_cast<unsigned>(SOCK_CLOEXEC) |
                         static_cast<unsigned>(SOCK_NONBLOCK));
    REQUIRE(::socketpair(AF_UNIX, type, 0, sv.data()) == 0);
    return {dbus::UniqueFd{sv[0]}, dbus::UniqueFd{sv[1]}};
}

void write_all(int fd, std::span<const std::byte> data) {
    std::size_t sent_total = 0;
    while (sent_total < data.size()) {
        const ssize_t sent =
            ::send(fd, data.data() + sent_total, data.size() - sent_total, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{.fd = fd, .events = POLLOUT, .revents = 0};
            REQUIRE(::poll(&pfd, 1, 2000) == 1);
            continue;
        }
        REQUIRE(sent > 0);
        sent_total += static_cast<std::size_t>(sent);
    }
}

void write_text(int fd, std::string_view text) {
    write_all(fd, std::as_bytes(std::span{text.data(), text.size()}));
}

void send_with_fds(int fd, std::span<const std::byte> data, std::span<const int> fds) {
    REQUIRE(!data.empty());
    iovec part{.iov_base = const_cast<std::byte*>(data.data()),  // NOLINT: sendmsg's iovec
               .iov_len = data.size()};
    msghdr msg{};
    msg.msg_iov = &part;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 32)> control{};
    if (!fds.empty()) {
        REQUIRE(fds.size() <= 32);
        const std::size_t fd_bytes = sizeof(int) * fds.size();
        msg.msg_control = control.data();
        msg.msg_controllen = static_cast<decltype(msg.msg_controllen)>(CMSG_SPACE(fd_bytes));
        cmsghdr* hdr = CMSG_FIRSTHDR(&msg);
        REQUIRE(hdr != nullptr);
        hdr->cmsg_level = SOL_SOCKET;
        hdr->cmsg_type = SCM_RIGHTS;
        hdr->cmsg_len = static_cast<decltype(hdr->cmsg_len)>(CMSG_LEN(fd_bytes));
        std::memcpy(CMSG_DATA(hdr), fds.data(), fd_bytes);
    }
    const ssize_t sent = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    REQUIRE(sent == static_cast<ssize_t>(data.size()));
}

std::string read_until_crlf(int fd) {
    std::string out;
    while (!out.ends_with("\r\n")) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        REQUIRE(::poll(&pfd, 1, 2000) == 1);
        char ch = 0;
        const ssize_t got = ::recv(fd, &ch, 1, 0);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        REQUIRE(got == 1);
        out.push_back(ch);
    }
    return out;
}

char read_one_byte(int fd) {
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    REQUIRE(::poll(&pfd, 1, 2000) == 1);
    char ch = 0;
    const ssize_t got = ::recv(fd, &ch, 1, 0);
    REQUIRE(got == 1);
    return ch;
}

// Pumps one or more connections with poll() until `done()` returns true or timeout elapses.
bool pump_until(std::span<dbus::Connection* const> conns, const std::function<bool()>& done,
                std::chrono::milliseconds limit = 5000ms) {
    const auto deadline = dbus::Connection::Clock::now() + limit;
    std::vector<pollfd> pfds;
    std::vector<dbus::Connection*> active;
    pfds.reserve(conns.size());
    active.reserve(conns.size());

    while (!done()) {
        const auto now = dbus::Connection::Clock::now();
        if (now >= deadline) {
            return false;
        }

        pfds.clear();
        active.clear();
        auto next_wake = deadline;
        for (dbus::Connection* conn : conns) {
            if (conn == nullptr || conn->lost() || conn->fd() < 0) {
                continue;
            }
            auto mask = static_cast<unsigned>(POLLIN);
            if (conn->wants_write()) {
                mask |= static_cast<unsigned>(POLLOUT);
            }
            pfds.push_back({.fd = conn->fd(), .events = static_cast<short>(mask), .revents = 0});
            active.push_back(conn);
            if (const auto d = conn->next_deadline(); d && *d < next_wake) {
                next_wake = *d;
            }
        }

        const auto wait_ms =
            std::max(std::chrono::milliseconds{0},
                     std::chrono::ceil<std::chrono::milliseconds>(next_wake - now));
        const int rc = pfds.empty() ? 0
                                    : ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()),
                                             static_cast<int>(wait_ms.count()));
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        REQUIRE(rc >= 0);

        for (std::size_t i = 0; i < pfds.size(); ++i) {
            const auto revents = static_cast<unsigned>(pfds[i].revents);
            if ((revents & static_cast<unsigned>(POLLOUT)) != 0U) {
                active[i]->on_writable();
            }
            const unsigned read_mask =
                static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLNVAL);
            if ((revents & read_mask) != 0U) {
                active[i]->on_readable();
            }
        }

        const auto after = dbus::Connection::Clock::now();
        for (dbus::Connection* conn : conns) {
            if (conn != nullptr && !conn->lost()) {
                conn->on_timeout(after);
            }
        }
    }
    return true;
}

bool pump_one(dbus::Connection& conn, const std::function<bool()>& done,
              std::chrono::milliseconds limit = 5000ms) {
    std::array<dbus::Connection*, 1> list{&conn};
    return pump_until(list, done, limit);
}

void complete_fake_auth(dbus::Connection& conn, int server_fd, bool agree_fd = true) {
    conn.on_writable();
    REQUIRE(read_one_byte(server_fd) == '\0');
    const std::string auth_line = read_until_crlf(server_fd);
    REQUIRE(auth_line.starts_with("AUTH EXTERNAL "));

    write_text(server_fd, "OK 0123456789abcdef0123456789abcdef\r\n");
    conn.on_readable();

    const std::string neg_line = read_until_crlf(server_fd);
    REQUIRE(neg_line == "NEGOTIATE_UNIX_FD\r\n");

    if (agree_fd) {
        write_text(server_fd, "AGREE_UNIX_FD\r\n");
    } else {
        write_text(server_fd, "ERROR Unix fd passing unsupported\r\n");
    }
    conn.on_readable();
    REQUIRE(read_until_crlf(server_fd) == "BEGIN\r\n");
}

dbus::Message make_signal(std::uint32_t serial, std::string_view sender, std::string_view path,
                          std::string_view iface, std::string_view member,
                          std::string_view text_arg) {
    dbus::Writer body;
    REQUIRE(body.string(text_arg).has_value());
    dbus::Header hdr{};
    hdr.type = dbus::MessageType::signal;
    hdr.serial = serial;
    hdr.sender = sender;
    hdr.path = path;
    hdr.interface = iface;
    hdr.member = member;
    auto msg = dbus::build_message(hdr, body);
    REQUIRE(msg.has_value());
    return std::move(*msg);
}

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

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    const int code = loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return code == 0;
}

std::chrono::microseconds thread_cpu() {
    rusage usage{};
    getrusage(RUSAGE_THREAD, &usage);
    return std::chrono::seconds{usage.ru_utime.tv_sec + usage.ru_stime.tv_sec} +
           std::chrono::microseconds{usage.ru_utime.tv_usec + usage.ru_stime.tv_usec};
}

}  // namespace

TEST_CASE("dbus address: valid unix path, abstract, guid, escaping, and list fallback") {
    {
        const auto addr = dbus::parse_address("unix:path=/run/user/1000/bus");
        REQUIRE(addr.has_value());
        CHECK(addr->kind == dbus::AddressKind::unix_path);
        CHECK(addr->target == "/run/user/1000/bus");
        CHECK(addr->guid.empty());
    }
    {
        const auto addr = dbus::parse_address(
            "unix:abstract=/tmp/dbus-abc_123,guid=0123456789abcdef0123456789abcdef");
        REQUIRE(addr.has_value());
        CHECK(addr->kind == dbus::AddressKind::unix_abstract);
        CHECK(addr->target == "/tmp/dbus-abc_123");
        CHECK(addr->guid == "0123456789abcdef0123456789abcdef");
    }
    {
        const auto addr = dbus::parse_address("unix:path=/tmp/my%20dir/bus%3a1%25x");
        REQUIRE(addr.has_value());
        CHECK(addr->kind == dbus::AddressKind::unix_path);
        CHECK(addr->target == "/tmp/my dir/bus:1%x");
    }
    {
        const auto addr = dbus::parse_address(
            "tcp:host=127.0.0.1,port=1234;nonce-tcp:host=127.0.0.1,port=5;unix:path=/run/bus");
        REQUIRE(addr.has_value());
        CHECK(addr->kind == dbus::AddressKind::unix_path);
        CHECK(addr->target == "/run/bus");
    }
    {
        const auto addr = dbus::parse_address("unix:path=/first;unix:path=/second");
        REQUIRE(addr.has_value());
        CHECK(addr->target == "/first");
    }
    {
        const auto addr = dbus::resolve_system_bus_address("");
        REQUIRE(addr.has_value());
        CHECK(addr->kind == dbus::AddressKind::unix_path);
        CHECK(addr->target == "/run/dbus/system_bus_socket");
    }
    {
        const auto addr = dbus::resolve_system_bus_address("unix:path=/custom/sys");
        REQUIRE(addr.has_value());
        CHECK(addr->target == "/custom/sys");
    }
}

TEST_CASE("dbus address: session fallback uses XDG_RUNTIME_DIR/bus only when socket exists") {
    const TempDir dir;
    CHECK_FALSE(dbus::resolve_session_bus_address("", dir.path.string()).has_value());

    // A regular file named "bus" is not a socket and must not be accepted.
    dir.write("bus", "not a socket");
    CHECK_FALSE(dbus::resolve_session_bus_address("", dir.path.string()).has_value());
    std::filesystem::remove(dir.path / "bus");

    const std::filesystem::path sock_path = dir.path / "bus";
    const int sock_type =
        static_cast<int>(static_cast<unsigned>(SOCK_STREAM) | static_cast<unsigned>(SOCK_CLOEXEC));
    dbus::UniqueFd listener{::socket(AF_UNIX, sock_type, 0)};
    REQUIRE(listener.valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string path_str = sock_path.string();
    REQUIRE(path_str.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, path_str.data(), path_str.size());
    REQUIRE(::bind(listener.get(),
                   reinterpret_cast<const sockaddr*>(&addr),  // NOLINT(*-reinterpret-cast): POSIX
                   sizeof(addr)) == 0);

    const auto resolved = dbus::resolve_session_bus_address("", dir.path.string());
    REQUIRE(resolved.has_value());
    CHECK(resolved->kind == dbus::AddressKind::unix_path);
    CHECK(resolved->target == path_str);
}

TEST_CASE("dbus address: rejected transports, bad escapes, empty and truncated entries") {
    const std::array<std::string_view, 25> bad_cases = {
        "",
        ";",
        ";;",
        ";unix:path=/run/bus",
        "unix:path=/run/bus;",
        "unix:path=/run/bus;;unix:path=/other",
        "unix",
        ":path=/run/bus",
        "unix:",
        "unix:path",
        "unix:path=",
        "unix:=val",
        "unix:path=/tmp/bus,",
        "unix:path=/tmp/bus,,guid=00",
        "unix:path=/tmp/a%2",
        "unix:path=/tmp/a%ZZ",
        "unix:path=/tmp/a%00b",
        "unix:path=/tmp/a b",
        "unix:path=/a,abstract=/b",
        "unix:guid=0123456789abcdef0123456789abcdef",
        "unix:path=/a,guid=abc",
        "unix:tmpdir=/tmp",
        "tcp:host=127.0.0.1,port=1234",
        "nonce-tcp:host=127.0.0.1,port=1234",
        "autolaunch:",
    };
    for (const std::string_view spec : bad_cases) {
        CAPTURE(spec);
        CHECK_FALSE(dbus::parse_address(spec).has_value());
    }
    CHECK_FALSE(dbus::parse_address("unixexec:path=/bin/true").has_value());
    CHECK_FALSE(dbus::parse_address("launchd:env=DBUS_LAUNCHD_SESSION_BUS_SOCKET").has_value());

    const std::string too_long = "unix:path=/" + std::string(120, 'a');
    CHECK_FALSE(dbus::parse_address(too_long).has_value());
}

TEST_CASE("dbus match rules: safe quoting and local signal matching") {
    dbus::MatchRule rule;
    rule.sender = "org.freedesktop.DBus";
    rule.path = "/org/freedesktop/DBus";
    rule.interface = "org.freedesktop.DBus";
    rule.member = "NameOwnerChanged";
    rule.arg0 = "a'b\\c,d";
    rule.has_arg0 = true;

    const auto text = dbus::format_match_rule(rule);
    REQUIRE(text.has_value());
    CHECK(*text ==
          "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
          "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='a'\\''b\\c,d'");

    // Rejects invalid names and simultaneous path + path_namespace.
    dbus::MatchRule bad;
    bad.path = "/a";
    bad.path_namespace = "/a";
    CHECK_FALSE(dbus::format_match_rule(bad).has_value());

    dbus::MatchRule bad_iface;
    bad_iface.interface = "not_valid";
    CHECK_FALSE(dbus::format_match_rule(bad_iface).has_value());

    const dbus::Message matching =
        make_signal(1, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                    "NameOwnerChanged", "a'b\\c,d");
    const auto view_ok = dbus::parse_message(matching.bytes);
    REQUIRE(view_ok.has_value());
    CHECK(dbus::matches_signal(rule, *view_ok));

    const dbus::Message wrong_sender = make_signal(
        2, ":1.9", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameOwnerChanged", "a'b\\c,d");
    const auto view_wrong_sender = dbus::parse_message(wrong_sender.bytes);
    REQUIRE(view_wrong_sender.has_value());
    CHECK_FALSE(dbus::matches_signal(rule, *view_wrong_sender));

    const dbus::Message wrong_arg =
        make_signal(3, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                    "NameOwnerChanged", "other");
    const auto view_wrong_arg = dbus::parse_message(wrong_arg.bytes);
    REQUIRE(view_wrong_arg.has_value());
    CHECK_FALSE(dbus::matches_signal(rule, *view_wrong_arg));
}

TEST_CASE("dbus auth: happy path, REJECTED, no AGREE_UNIX_FD, overlong line, garbage, tail bytes") {
    SUBCASE("happy path with NEGOTIATE_UNIX_FD") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        bool ready_called = false;
        conn.set_ready_handler([&] { ready_called = true; });
        complete_fake_auth(conn, server_fd.get(), true);

        CHECK(conn.ready());
        CHECK(ready_called);
        CHECK(conn.unix_fds_agreed());
    }

    SUBCASE("REJECTED terminates the connection") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        int lost_count = 0;
        conn.set_lost_handler([&](dbus::Error) { ++lost_count; });

        conn.on_writable();
        REQUIRE(read_one_byte(server_fd.get()) == '\0');
        REQUIRE(read_until_crlf(server_fd.get()).starts_with("AUTH EXTERNAL "));
        write_text(server_fd.get(), "REJECTED EXTERNAL\r\n");
        conn.on_readable();

        CHECK(conn.lost());
        CHECK(lost_count == 1);
    }

    SUBCASE("missing AGREE_UNIX_FD succeeds without fd passing and refuses outgoing fds") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        complete_fake_auth(conn, server_fd.get(), false);
        CHECK(conn.ready());
        CHECK_FALSE(conn.unix_fds_agreed());

        std::array<int, 2> p{-1, -1};
        REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
        dbus::UniqueFd r{p[0]};
        dbus::UniqueFd w{p[1]};
        dbus::Writer body;
        REQUIRE(body.unix_fd(r.get()).has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = "/test";
        hdr.interface = "org.example.Test";
        hdr.member = "Ping";
        CHECK_FALSE(conn.send(hdr, body).has_value());
    }

    SUBCASE("overlong auth line fails the connection") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        conn.on_writable();
        REQUIRE(read_one_byte(server_fd.get()) == '\0');
        REQUIRE(read_until_crlf(server_fd.get()).starts_with("AUTH EXTERNAL "));

        const std::string huge(dbus::Auth::kMaxLineBytes + 64, 'A');
        write_text(server_fd.get(), huge);
        conn.on_readable();
        CHECK(conn.lost());
    }

    SUBCASE("garbage, DEL byte, and bare LF fail the connection") {
        for (const std::string_view bad :
             {"WHAT\r\n", "OK not-hex!\r\n", "OK 00\n", "OK 00\x7f\r\n", "ERROR oops\r\n"}) {
            CAPTURE(bad);
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;

            conn.on_writable();
            REQUIRE(read_one_byte(server_fd.get()) == '\0');
            REQUIRE(read_until_crlf(server_fd.get()).starts_with("AUTH EXTERNAL "));
            write_text(server_fd.get(), bad);
            conn.on_readable();
            CHECK(conn.lost());
        }
    }

    SUBCASE("message bytes arriving in the same recv() right after AGREE_UNIX_FD are framed") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        std::string received;
        dbus::MatchRule rule;
        rule.path = "/test";
        rule.interface = "org.example.Test";
        rule.member = "AfterBegin";
        REQUIRE(conn.add_match(rule,
                               [&](const dbus::ReceivedMessage& msg) {
                                   auto reader = msg.reader();
                                   auto s = reader.string();
                                   REQUIRE(s.has_value());
                                   received.assign(*s);
                               })
                    .has_value());

        conn.on_writable();
        REQUIRE(read_one_byte(server_fd.get()) == '\0');
        REQUIRE(read_until_crlf(server_fd.get()).starts_with("AUTH EXTERNAL "));
        write_text(server_fd.get(), "OK 0123456789abcdef0123456789abcdef\r\n");
        conn.on_readable();
        REQUIRE(read_until_crlf(server_fd.get()) == "NEGOTIATE_UNIX_FD\r\n");

        const dbus::Message sig =
            make_signal(1, ":1.1", "/test", "org.example.Test", "AfterBegin", "hello-tail");
        constexpr std::string_view agree = "AGREE_UNIX_FD\r\n";
        std::vector<std::byte> combined;
        combined.reserve(agree.size() + sig.bytes.size());
        const auto agree_bytes = std::as_bytes(std::span{agree.data(), agree.size()});
        combined.insert(combined.end(), agree_bytes.begin(), agree_bytes.end());
        combined.insert(combined.end(), sig.bytes.begin(), sig.bytes.end());
        write_all(server_fd.get(), combined);

        conn.on_readable();
        CHECK(read_until_crlf(server_fd.get()) == "BEGIN\r\n");
        CHECK(conn.ready());
        CHECK(received == "hello-tail");
    }
}

TEST_CASE("dbus framing: byte-by-byte delivery, coalesced messages, limit and extra fd rejection") {
    SUBCASE("byte-by-byte and multiple messages in one recv()") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::vector<std::string> got;
        dbus::MatchRule rule;
        rule.path = "/test";
        rule.interface = "org.example.Test";
        rule.member = "Tick";
        REQUIRE(conn.add_match(rule,
                               [&](const dbus::ReceivedMessage& msg) {
                                   auto reader = msg.reader();
                                   auto s = reader.string();
                                   REQUIRE(s.has_value());
                                   got.emplace_back(*s);
                               })
                    .has_value());

        // First message delivered 1 byte at a time.
        const dbus::Message first =
            make_signal(1, ":1.1", "/test", "org.example.Test", "Tick", "one-by-one");
        for (const std::byte b : first.bytes) {
            write_all(server_fd.get(), std::span{&b, 1});
            conn.on_readable();
        }
        REQUIRE(got.size() == 1);
        CHECK(got[0] == "one-by-one");

        // Three messages coalesced into a single send()/recv().
        const dbus::Message m2 = make_signal(2, ":1.1", "/test", "org.example.Test", "Tick", "two");
        const dbus::Message m3 =
            make_signal(3, ":1.1", "/test", "org.example.Test", "Tick", "three");
        const dbus::Message m4 =
            make_signal(4, ":1.1", "/test", "org.example.Test", "Tick", "four");
        std::vector<std::byte> batch;
        batch.reserve(m2.bytes.size() + m3.bytes.size() + m4.bytes.size());
        batch.insert(batch.end(), m2.bytes.begin(), m2.bytes.end());
        batch.insert(batch.end(), m3.bytes.begin(), m3.bytes.end());
        batch.insert(batch.end(), m4.bytes.begin(), m4.bytes.end());
        write_all(server_fd.get(), batch);
        conn.on_readable();

        REQUIRE(got.size() == 4);
        CHECK(got[1] == "two");
        CHECK(got[2] == "three");
        CHECK(got[3] == "four");
    }

    SUBCASE("framing errors above spec limits or bad byte order fail right after 16-byte prefix") {
        // Little-endian header claiming 128 MiB body + 32 B header (above kMaxMessageBytes).
        const std::array<std::uint8_t, 16> above_spec = {
            'l', 1, 0, 1, 0x00, 0x00, 0x00, 0x08, 1, 0, 0, 0, 16, 0, 0, 0,
        };
        // Unknown endianness byte.
        const std::array<std::uint8_t, 16> bad_endian = {
            'x', 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 16, 0, 0, 0,
        };
        // Header fields array longer than kMaxArrayBytes (64 MiB + 1).
        const std::array<std::uint8_t, 16> bad_fields = {
            'l', 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0x01, 0x00, 0x00, 0x04,
        };
        for (const auto& prefix : {above_spec, bad_endian, bad_fields}) {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            write_all(server_fd.get(), std::as_bytes(std::span{prefix}));
            conn.on_readable();
            CHECK(conn.lost());
        }
    }

    SUBCASE("extra SCM_RIGHTS beyond header unix_fds fails connection without leaking fds") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        const int fds_before = count_open_fds();
        {
            std::array<int, 2> p{-1, -1};
            REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd r{p[0]};
            dbus::UniqueFd w{p[1]};

            // Message declares 0 unix_fds, but we attach 1 fd on the wire.
            const dbus::Message sig =
                make_signal(1, ":1.1", "/test", "org.example.Test", "BadFd", "payload");
            const std::array<int, 1> extra{r.get()};
            send_with_fds(server_fd.get(), sig.bytes, extra);
            conn.on_readable();
            CHECK(conn.lost());
        }
        // Client closed its socket too, so open fds must not have grown.
        if (fds_before >= 0) {
            CHECK(count_open_fds() <= fds_before);
        }
    }

    SUBCASE("spoofed reply from a foreign sender is ignored") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::string reply_value;
        const dbus::CallParams params{
            .destination = ":1.10",
            .path = "/obj",
            .interface = "org.example.Iface",
            .member = "Echo",
        };
        const auto serial =
            conn.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                REQUIRE(r.has_value());
                auto reader = r->reader();
                auto s = reader.string();
                REQUIRE(s.has_value());
                reply_value.assign(*s);
            });
        REQUIRE(serial.has_value());
        conn.on_writable();

        // Spoofed reply from :1.99 with the same reply_serial.
        {
            dbus::Writer body;
            REQUIRE(body.string("spoofed").has_value());
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_return;
            hdr.serial = 10;
            hdr.reply_serial = *serial;
            hdr.sender = ":1.99";
            const auto spoof = dbus::build_message(hdr, body);
            REQUIRE(spoof.has_value());
            write_all(server_fd.get(), spoof->bytes);
            conn.on_readable();
            CHECK(reply_value.empty());
        }
        // Legitimate reply from :1.10.
        {
            dbus::Writer body;
            REQUIRE(body.string("genuine").has_value());
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_return;
            hdr.serial = 11;
            hdr.reply_serial = *serial;
            hdr.sender = ":1.10";
            const auto genuine = dbus::build_message(hdr, body);
            REQUIRE(genuine.has_value());
            write_all(server_fd.get(), genuine->bytes);
            conn.on_readable();
            CHECK(reply_value == "genuine");
        }
    }
}

TEST_CASE(
    "dbus transport on private dbus-daemon: Hello, calls, errors, timeout, signals, fd passing") {
    const TempDir dir;
    const std::filesystem::path socket = dir.path / "bus";
    PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }

    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());

    auto c1_res = dbus::Connection::connect(*address);
    REQUIRE(c1_res.has_value());
    dbus::Connection& c1 = **c1_res;

    REQUIRE(pump_one(c1, [&] { return c1.ready() || c1.lost(); }));
    REQUIRE(c1.ready());
    CHECK(c1.unique_name().starts_with(':'));
    CHECK(c1.unix_fds_agreed());

    // GetId on org.freedesktop.DBus.
    {
        bool done = false;
        std::string bus_id;
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "GetId",
        };
        REQUIRE(c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                      REQUIRE(r.has_value());
                      auto reader = r->reader();
                      auto id = reader.string();
                      REQUIRE(id.has_value());
                      REQUIRE(reader.finish().has_value());
                      bus_id.assign(*id);
                      done = true;
                  }).has_value());
        REQUIRE(pump_one(c1, [&] { return done; }));
        CHECK_FALSE(bus_id.empty());
    }

    // ListNames includes our own unique name.
    {
        bool done = false;
        bool saw_self = false;
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "ListNames",
        };
        REQUIRE(c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                      REQUIRE(r.has_value());
                      auto reader = r->reader();
                      REQUIRE(reader.enter_array().has_value());
                      while (!reader.at_end()) {
                          auto name = reader.string();
                          REQUIRE(name.has_value());
                          if (*name == c1.unique_name()) {
                              saw_self = true;
                          }
                      }
                      REQUIRE(reader.leave().has_value());
                      REQUIRE(reader.finish().has_value());
                      done = true;
                  }).has_value());
        REQUIRE(pump_one(c1, [&] { return done; }));
        CHECK(saw_self);
    }

    // Unknown method yields a remote ERROR reply.
    {
        bool done = false;
        dbus::CallError got_error;
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "DefinitelyDoesNotExist",
        };
        REQUIRE(c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                      REQUIRE_FALSE(r.has_value());
                      got_error = r.error();
                      done = true;
                  }).has_value());
        REQUIRE(pump_one(c1, [&] { return done; }));
        CHECK(got_error.kind == dbus::CallErrorKind::remote);
        CHECK(got_error.name == "org.freedesktop.DBus.Error.UnknownMethod");
    }

    // Second connection for signals and timeout tests.
    auto c2_res = dbus::Connection::connect(*address);
    REQUIRE(c2_res.has_value());
    dbus::Connection& c2 = **c2_res;
    REQUIRE(pump_one(c2, [&] { return c2.ready() || c2.lost(); }));
    REQUIRE(c2.ready());

    // Timeout on a call that the peer intentionally ignores.
    {
        c2.set_method_call_handler([](dbus::ReceivedMessage) {
            // Intentionally do not reply so c1 times out.
        });
        bool done = false;
        dbus::CallError got_error;
        const dbus::CallParams params{
            .destination = c2.unique_name(),
            .path = "/slow",
            .interface = "org.example.Slow",
            .member = "Hang",
            .timeout = 80ms,
        };
        REQUIRE(c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                      REQUIRE_FALSE(r.has_value());
                      got_error = r.error();
                      done = true;
                  }).has_value());
        std::array<dbus::Connection*, 2> both{&c1, &c2};
        REQUIRE(pump_until(both, [&] { return done; }));
        CHECK(got_error.kind == dbus::CallErrorKind::timeout);
        c2.set_method_call_handler({});
    }

    // Cancelling a pending call suppresses both late replies and timeouts.
    {
        bool callback_invoked = false;
        c2.set_method_call_handler([](dbus::ReceivedMessage) {});
        const dbus::CallParams params{
            .destination = c2.unique_name(),
            .path = "/cancel",
            .interface = "org.example.Cancel",
            .member = "Wait",
            .timeout = 30ms,
        };
        const auto id = c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError>) {
            callback_invoked = true;
        });
        REQUIRE(id.has_value());
        CHECK(c1.cancel_call(*id));
        CHECK_FALSE(c1.cancel_call(*id));
        c1.on_timeout(dbus::Connection::Clock::now() + 100ms);
        CHECK_FALSE(callback_invoked);
        c2.set_method_call_handler({});
    }

    // NameOwnerChanged signal when c2 requests a well-known name.
    {
        constexpr std::string_view owned_name = "org.nordend.TestSignalTarget";
        dbus::MatchRule rule;
        rule.sender = std::string{kBusService};
        rule.path = std::string{kBusPath};
        rule.interface = std::string{kBusService};
        rule.member = "NameOwnerChanged";
        rule.arg0 = std::string{owned_name};
        rule.has_arg0 = true;

        bool match_ready = false;
        int signal_hits = 0;
        std::string new_owner;
        const auto sub_id = c1.add_match(
            rule,
            [&](const dbus::ReceivedMessage& msg) {
                auto reader = msg.reader();
                const auto name = reader.string();
                const auto old_own = reader.string();
                const auto new_own = reader.string();
                REQUIRE(name.has_value());
                REQUIRE(old_own.has_value());
                REQUIRE(new_own.has_value());
                if (*name == owned_name && !new_own->empty()) {
                    ++signal_hits;
                    new_owner.assign(*new_own);
                }
            },
            [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                REQUIRE(r.has_value());
                match_ready = true;
            });
        REQUIRE(sub_id.has_value());
        REQUIRE(pump_one(c1, [&] { return match_ready; }));

        bool requested = false;
        dbus::Writer req_body;
        REQUIRE(req_body.string(owned_name).has_value());
        REQUIRE(req_body.uint32(0).has_value());
        const dbus::CallParams req_params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        REQUIRE(c2.call(req_params, req_body,
                        [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                            REQUIRE(r.has_value());
                            requested = true;
                        })
                    .has_value());

        std::array<dbus::Connection*, 2> both{&c1, &c2};
        REQUIRE(pump_until(both, [&] { return requested && signal_hits > 0; }));
        CHECK(signal_hits == 1);
        CHECK(new_owner == c2.unique_name());

        c1.remove_match(*sub_id);
        REQUIRE(pump_one(c1, [&] { return !c1.wants_write(); }));
    }

    // Passing a pipe file descriptor to ourselves over the private daemon and checking for leaks.
    {
        const int fds_before = count_open_fds();
        {
            std::string received_payload;
            bool got_call = false;
            c1.set_method_call_handler([&](dbus::ReceivedMessage msg) {
                REQUIRE(msg.header().member == "TakePipe");
                REQUIRE(msg.fds.size() == 1);
                auto reader = msg.reader();
                const auto idx = reader.unix_fd();
                REQUIRE(idx.has_value());
                REQUIRE(*idx == 0);
                REQUIRE(reader.finish().has_value());

                std::array<char, 32> buf{};
                const ssize_t n = ::read(msg.fds[0].get(), buf.data(), buf.size());
                REQUIRE(n > 0);
                received_payload.assign(buf.data(), static_cast<std::size_t>(n));
                got_call = true;
            });

            std::array<int, 2> pipe_fds{-1, -1};
            REQUIRE(::pipe2(pipe_fds.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd pipe_read{pipe_fds[0]};
            dbus::UniqueFd pipe_write{pipe_fds[1]};

            constexpr std::string_view secret = "nordend-fd-pass";
            REQUIRE(::write(pipe_write.get(), secret.data(), secret.size()) ==
                    static_cast<ssize_t>(secret.size()));
            pipe_write.reset();

            dbus::Writer body;
            REQUIRE(body.unix_fd(pipe_read.get()).has_value());
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_call;
            hdr.flags = dbus::kNoReplyExpected;
            hdr.destination = c1.unique_name();
            hdr.path = "/self";
            hdr.interface = "org.nordend.Self";
            hdr.member = "TakePipe";
            REQUIRE(c1.send(hdr, body).has_value());
            // Drop our read end immediately: Connection must keep its own dup until sendmsg().
            pipe_read.reset();

            REQUIRE(pump_one(c1, [&] { return got_call; }));
            CHECK(received_payload == secret);
            c1.set_method_call_handler({});
        }
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }
    }
}

TEST_CASE("dbus loop: daemon going away notifies pending calls once and stops waking EventLoop") {
    const TempDir dir;
    const std::filesystem::path socket = dir.path / "bus";
    PrivateBus daemon{socket};
    if (!daemon.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }

    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());

    EventLoop loop;
    auto c1_res = dbus::Connection::connect(*address);
    auto c2_res = dbus::Connection::connect(*address);
    REQUIRE(c1_res.has_value());
    REQUIRE(c2_res.has_value());
    dbus::Connection& c1 = **c1_res;
    dbus::Connection& c2 = **c2_res;

    DbusLoop bus1{loop, c1, "test-1"};
    DbusLoop bus2{loop, c2, "test-2"};

    REQUIRE(run_until(loop, [&] { return c1.ready() && c2.ready(); }));

    // Leave a call pending from c1 to c2 (c2 swallows it), then kill the daemon.
    c2.set_method_call_handler([](dbus::ReceivedMessage) {});
    int call_errors = 0;
    dbus::CallErrorKind error_kind = dbus::CallErrorKind::protocol;
    const dbus::CallParams params{
        .destination = c2.unique_name(),
        .path = "/hang",
        .interface = "org.example.Hang",
        .member = "Wait",
        .timeout = 10s,
    };
    REQUIRE(c1.call(params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                  REQUIRE_FALSE(r.has_value());
                  ++call_errors;
                  error_kind = r.error().kind;
              }).has_value());
    bus1.sync();

    int lost_notifications = 0;
    bus1.set_lost_handler([&] { ++lost_notifications; });

    daemon.kill();
    REQUIRE(run_until(loop, [&] { return bus1.lost() && bus2.lost(); }));
    CHECK(c1.lost());
    CHECK(bus1.lost());
    CHECK(lost_notifications == 1);
    CHECK(call_errors == 1);
    CHECK(error_kind == dbus::CallErrorKind::disconnected);

    // Closed sockets must no longer spin the loop.
    const auto before = thread_cpu();
    const auto stop = loop.add_timer(200ms, 0ms, [&loop] { loop.quit(0); });
    CHECK(loop.run() == 0);
    loop.remove(stop);
    CHECK(thread_cpu() - before < 50ms);
}

TEST_CASE(
    "dbus transport review regressions: reentrancy, destruction, partial sendmsg, limits, "
    "timeouts, lost state") {
    SUBCASE("destroying DbusLoop inside a pending call callback during disconnect does not UAF") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        EventLoop loop;
        auto bus_loop = std::make_unique<DbusLoop>(loop, conn, "reentrant-destroy");
        bool lost_called = false;
        bus_loop->set_lost_handler([&] { lost_called = true; });

        bool call_notified = false;
        const dbus::CallParams params{
            .destination = ":1.2",
            .path = "/obj",
            .interface = "org.example.Iface",
            .member = "Wait",
        };
        REQUIRE(conn.call(params,
                          [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                              REQUIRE_FALSE(r.has_value());
                              CHECK(r.error().kind == dbus::CallErrorKind::disconnected);
                              call_notified = true;
                              // Destroys DbusLoop while fail_connection() is still running.
                              bus_loop.reset();
                          })
                    .has_value());
        bus_loop->sync();

        server_fd.reset();
        REQUIRE(run_until(loop, [&] { return call_notified; }));
        CHECK(conn.lost());
        CHECK(bus_loop == nullptr);
        CHECK_FALSE(lost_called);
    }

    SUBCASE("destroying Connection inside ready, method_call, and signal callbacks is safe") {
        // Destroy inside ready_handler_, with case-insensitive GUID match.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn = dbus::Connection::from_fd(std::move(client_fd), opts,
                                                  "0123456789abcdef0123456789abcdef");
            REQUIRE(conn.has_value());
            bool ready_hit = false;
            (*conn)->set_ready_handler([&] {
                ready_hit = true;
                conn->reset();
            });
            (*conn)->on_writable();
            REQUIRE(read_one_byte(server_fd.get()) == '\0');
            REQUIRE(read_until_crlf(server_fd.get()).starts_with("AUTH EXTERNAL "));
            write_text(server_fd.get(), "OK 0123456789ABCDEF0123456789abcdef\r\n");
            (*conn)->on_readable();
            REQUIRE(read_until_crlf(server_fd.get()) == "NEGOTIATE_UNIX_FD\r\n");
            write_text(server_fd.get(), "AGREE_UNIX_FD\r\n");
            (*conn)->on_readable();
            CHECK(ready_hit);
            CHECK(*conn == nullptr);
        }

        // Replace method_call_handler_ from inside itself, then destroy Connection inside signal.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn.has_value());
            complete_fake_auth(**conn, server_fd.get(), true);

            int method_hits = 0;
            (*conn)->set_method_call_handler([&](dbus::ReceivedMessage) {
                ++method_hits;
                (*conn)->set_method_call_handler({});
            });

            dbus::Header call_hdr{};
            call_hdr.type = dbus::MessageType::method_call;
            call_hdr.flags = dbus::kNoReplyExpected;
            call_hdr.serial = 1;
            call_hdr.path = "/obj";
            call_hdr.interface = "org.example.Iface";
            call_hdr.member = "Ping";
            const auto call_msg = dbus::build_message(call_hdr);
            REQUIRE(call_msg.has_value());
            write_all(server_fd.get(), call_msg->bytes);
            (*conn)->on_readable();
            CHECK(method_hits == 1);

            int sig_hits = 0;
            dbus::MatchRule rule;
            rule.path = "/test";
            rule.interface = "org.example.Test";
            rule.member = "Bye";
            REQUIRE((*conn)
                        ->add_match(rule,
                                    [&](const dbus::ReceivedMessage&) {
                                        ++sig_hits;
                                        conn->reset();
                                    })
                        .has_value());
            REQUIRE((*conn)
                        ->add_match(rule, [&](const dbus::ReceivedMessage&) { ++sig_hits; })
                        .has_value());

            const dbus::Message sig =
                make_signal(2, ":1.1", "/test", "org.example.Test", "Bye", "now");
            write_all(server_fd.get(), sig.bytes);
            (*conn)->on_readable();
            CHECK(sig_hits == 1);
            CHECK(*conn == nullptr);
        }
    }

    SUBCASE("partial sendmsg() sends SCM_RIGHTS once on the first byte and delivers full payload") {
        auto [client_fd, server_fd] = make_socketpair();
        const int small_buf = 4096;
        [[maybe_unused]] const int set_snd =
            ::setsockopt(client_fd.get(), SOL_SOCKET, SO_SNDBUF, &small_buf, sizeof(small_buf));
        [[maybe_unused]] const int set_rcv =
            ::setsockopt(server_fd.get(), SOL_SOCKET, SO_RCVBUF, &small_buf, sizeof(small_buf));

        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        // Large payload (512 KiB) forces multiple partial sendmsg() calls with EAGAIN.
        std::array<int, 2> p{-1, -1};
        REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
        dbus::UniqueFd r{p[0]};
        dbus::UniqueFd w{p[1]};
        REQUIRE(::write(w.get(), "ok", 2) == 2);
        w.reset();

        const std::vector<std::byte> payload(std::size_t{512} * 1024U, std::byte{0x5A});
        dbus::Writer body;
        REQUIRE(body.unix_fd(r.get()).has_value());
        REQUIRE(body.bytes(payload).has_value());

        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = "/big";
        hdr.interface = "org.example.Big";
        hdr.member = "Blob";
        REQUIRE(conn.send(hdr, body).has_value());
        r.reset();

        conn.on_writable();
        std::vector<std::byte> received;
        std::vector<dbus::UniqueFd> received_fds;
        std::array<std::byte, 16384> chunk{};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 8)> control{};

        const auto read_deadline = dbus::Connection::Clock::now() + 5s;
        while (dbus::Connection::Clock::now() < read_deadline) {
            if (conn.wants_write()) {
                conn.on_writable();
            }
            iovec part{.iov_base = chunk.data(), .iov_len = chunk.size()};
            msghdr msg{};
            msg.msg_iov = &part;
            msg.msg_iovlen = 1;
            msg.msg_control = control.data();
            msg.msg_controllen = static_cast<decltype(msg.msg_controllen)>(control.size());
            const int rflags = static_cast<int>(static_cast<unsigned>(MSG_CMSG_CLOEXEC) |
                                                static_cast<unsigned>(MSG_DONTWAIT));
            const ssize_t got = ::recvmsg(server_fd.get(), &msg, rflags);
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                pollfd pfd{.fd = server_fd.get(), .events = POLLIN, .revents = 0};
                REQUIRE(::poll(&pfd, 1, 2000) >= 0);
                continue;
            }
            REQUIRE(got > 0);
            for (cmsghdr* ch = CMSG_FIRSTHDR(&msg); ch != nullptr;
                 ch = next_cmsg_header(&msg, ch)) {
                if (ch->cmsg_level == SOL_SOCKET && ch->cmsg_type == SCM_RIGHTS) {
                    const std::size_t cnt =
                        (static_cast<std::size_t>(ch->cmsg_len) - CMSG_LEN(0)) / sizeof(int);
                    for (std::size_t i = 0; i < cnt; ++i) {
                        int fd = -1;
                        std::memcpy(&fd, CMSG_DATA(ch) + (i * sizeof(int)), sizeof(int));
                        received_fds.emplace_back(fd);
                    }
                }
            }
            received.insert(received.end(), chunk.begin(),
                            chunk.begin() + static_cast<std::ptrdiff_t>(got));
            if (received.size() >= dbus::kHeaderPrefixBytes) {
                const auto total = dbus::message_size(received);
                REQUIRE(total.has_value());
                if (received.size() == *total) {
                    break;
                }
            }
        }

        CHECK_FALSE(conn.wants_write());
        REQUIRE(received_fds.size() == 1);
        const auto parsed = dbus::parse_message(received, received_fds.size());
        REQUIRE(parsed.has_value());
        auto reader = parsed->reader();
        const auto fd_idx = reader.unix_fd();
        REQUIRE(fd_idx.has_value());
        CHECK(*fd_idx == 0);
        const auto got_bytes = reader.bytes();
        REQUIRE(got_bytes.has_value());
        CHECK(got_bytes->size() == payload.size());

        std::array<char, 4> check_buf{};
        CHECK(::read(received_fds[0].get(), check_buf.data(), 2) == 2);
        CHECK(std::string_view{check_buf.data(), 2} == "ok");
    }

    SUBCASE(
        "queue limits, cancel_call reclamation, timeout validation, handshake timeout, and "
        "post-lost invariants") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = true;
        opts.max_outgoing_messages = 2;
        opts.max_pending_calls = 2;
        opts.handshake_timeout = 50ms;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts,
                                                  "0123456789ABCDEF0123456789ABCDEF");
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;

        // Empty destination on a bus connection and negative timeout are rejected up front.
        const dbus::CallParams no_dest{
            .destination = "", .path = "/a", .interface = "org.a.B", .member = "M"};
        CHECK_FALSE(conn.call(no_dest, {}).has_value());

        const dbus::CallParams neg_timeout{.destination = "org.a.B",
                                           .path = "/a",
                                           .interface = "org.a.B",
                                           .member = "M",
                                           .timeout = -5ms};
        CHECK_FALSE(conn.call(neg_timeout, {}).has_value());

        // Huge timeout must not overflow steady_clock::time_point.
        const dbus::CallParams huge_timeout{.destination = "org.a.B",
                                            .path = "/a",
                                            .interface = "org.a.B",
                                            .member = "M",
                                            .timeout = std::chrono::milliseconds::max()};
        const auto id1 = conn.call(huge_timeout, {});
        REQUIRE(id1.has_value());
        const auto id2 = conn.call(huge_timeout, {});
        REQUIRE(id2.has_value());
        // Queue / pending cap reached (2).
        CHECK_FALSE(conn.call(huge_timeout, {}).has_value());

        // Cancelling an unsent deferred call reclaims both pending and outgoing queue slots.
        CHECK(conn.cancel_call(*id1));
        const auto id3 = conn.call(huge_timeout, {});
        REQUIRE(id3.has_value());

        // Handshake timeout transitions to lost and fails remaining pending calls once.
        int lost_hits = 0;
        conn.set_lost_handler([&](dbus::Error) { ++lost_hits; });
        REQUIRE(conn.next_deadline().has_value());
        conn.on_timeout(dbus::Connection::Clock::now() + 200ms);
        CHECK(conn.lost());
        CHECK(lost_hits == 1);
        CHECK(conn.fd() == -1);
        CHECK_FALSE(conn.wants_write());
        CHECK_FALSE(conn.next_deadline().has_value());

        // Post-lost operations are clean errors or no-ops.
        CHECK_FALSE(conn.call(huge_timeout, {}).has_value());
        dbus::Header h{};
        h.type = dbus::MessageType::signal;
        h.path = "/a";
        h.interface = "org.a.B";
        h.member = "M";
        CHECK_FALSE(conn.send(h).has_value());
        dbus::MatchRule rule;
        rule.path = "/a";
        CHECK_FALSE(conn.add_match(rule, {}).has_value());
        conn.on_readable();
        conn.on_writable();
        conn.on_timeout();
        conn.close();
        CHECK(lost_hits == 1);
    }

    SUBCASE("extra SCM_RIGHTS closes fds before invoking lost_handler_") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        const int fds_before = count_open_fds();
        int fds_in_lost_handler = -1;
        conn.set_lost_handler([&](dbus::Error) { fds_in_lost_handler = count_open_fds(); });

        {
            std::array<int, 2> p{-1, -1};
            REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd r{p[0]};
            dbus::UniqueFd w{p[1]};
            const dbus::Message sig =
                make_signal(1, ":1.1", "/test", "org.example.Test", "ExtraFd", "x");
            const std::array<int, 1> extra{r.get()};
            send_with_fds(server_fd.get(), sig.bytes, extra);
            r.reset();
            w.reset();
            conn.on_readable();
        }
        CHECK(conn.lost());
        if (fds_before >= 0) {
            // Client socket was also closed before lost_handler_, so fds must be < fds_before.
            CHECK(fds_in_lost_handler >= 0);
            CHECK(fds_in_lost_handler < fds_before);
        }
    }

    SUBCASE(
        "cancel_call and close from inside on_timeout and fail_connection prevent stale or "
        "duplicate callbacks") {
        // cancel_call(id2) from id1's timeout callback suppresses id2's timeout callback.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            dbus::Connection::CallId id2 = 0;
            int cb1_hits = 0;
            int cb2_hits = 0;
            const dbus::CallParams params{.destination = ":1.2",
                                          .path = "/obj",
                                          .interface = "org.example.Iface",
                                          .member = "Wait",
                                          .timeout = 20ms};
            REQUIRE(conn.call(params,
                              [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                  REQUIRE_FALSE(r.has_value());
                                  CHECK(r.error().kind == dbus::CallErrorKind::timeout);
                                  ++cb1_hits;
                                  CHECK(conn.cancel_call(id2));
                              })
                        .has_value());
            const auto res2 = conn.call(
                params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError>) { ++cb2_hits; });
            REQUIRE(res2.has_value());
            id2 = *res2;

            conn.on_timeout(dbus::Connection::Clock::now() + 100ms);
            CHECK(cb1_hits == 1);
            CHECK(cb2_hits == 0);
        }

        // close() from id1's timeout callback notifies id2 exactly once (as disconnected).
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            int cb1_hits = 0;
            int cb2_hits = 0;
            dbus::CallErrorKind cb2_kind = dbus::CallErrorKind::protocol;
            const dbus::CallParams params{.destination = ":1.2",
                                          .path = "/obj",
                                          .interface = "org.example.Iface",
                                          .member = "Wait",
                                          .timeout = 20ms};
            REQUIRE(conn.call(params,
                              [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                  REQUIRE_FALSE(r.has_value());
                                  ++cb1_hits;
                                  conn.close();
                              })
                        .has_value());
            REQUIRE(conn.call(params,
                              [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                  REQUIRE_FALSE(r.has_value());
                                  ++cb2_hits;
                                  cb2_kind = r.error().kind;
                              })
                        .has_value());

            conn.on_timeout(dbus::Connection::Clock::now() + 100ms);
            CHECK(cb1_hits == 1);
            CHECK(cb2_hits == 1);
            CHECK(cb2_kind == dbus::CallErrorKind::disconnected);
        }

        // cancel_call(id2) from id1's disconnect callback suppresses id2 during fail_connection().
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            dbus::Connection::CallId id2 = 0;
            int cb1_hits = 0;
            int cb2_hits = 0;
            const dbus::CallParams params{.destination = ":1.2",
                                          .path = "/obj",
                                          .interface = "org.example.Iface",
                                          .member = "Wait"};
            REQUIRE(conn.call(params,
                              [&](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                  REQUIRE_FALSE(r.has_value());
                                  CHECK(r.error().kind == dbus::CallErrorKind::disconnected);
                                  ++cb1_hits;
                                  CHECK(conn.cancel_call(id2));
                              })
                        .has_value());
            const auto res2 = conn.call(
                params, [&](std::expected<dbus::ReceivedMessage, dbus::CallError>) { ++cb2_hits; });
            REQUIRE(res2.has_value());
            id2 = *res2;

            conn.close();
            CHECK(cb1_hits == 1);
            CHECK(cb2_hits == 0);
        }
    }
}

TEST_CASE("dbus resilience: oversized messages, excess fds, coalesced fds, and malformed headers") {
    SUBCASE("oversized message between two valid signals is skipped streaming without fd leaks") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        opts.limits.max_message_bytes = 512;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::vector<std::string> got;
        dbus::MatchRule rule;
        rule.path = "/test";
        rule.interface = "org.example.Test";
        rule.member = "Tick";
        REQUIRE(conn.add_match(rule,
                               [&](const dbus::ReceivedMessage& msg) {
                                   auto reader = msg.reader();
                                   auto text = reader.string();
                                   REQUIRE(text.has_value());
                                   got.emplace_back(*text);
                               })
                    .has_value());

        const int fds_before = count_open_fds();
        {
            const dbus::Message before =
                make_signal(1, ":1.1", "/test", "org.example.Test", "Tick", "before");
            write_all(server_fd.get(), before.bytes);
            conn.on_readable();

            // Oversized 64 KiB signal carrying 1 fd, streamed in 8 KiB chunks.
            std::array<int, 2> pipe_fds{-1, -1};
            REQUIRE(::pipe2(pipe_fds.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd pipe_r{pipe_fds[0]};
            dbus::UniqueFd pipe_w{pipe_fds[1]};

            const dbus::Limits large_limits{.max_message_bytes = std::size_t{1} << 20U,
                                            .max_array_bytes = std::size_t{1} << 20U,
                                            .max_fds = 16};
            dbus::Writer big_body{large_limits};
            REQUIRE(big_body.unix_fd(pipe_r.get()).has_value());
            const std::vector<std::byte> blob(std::size_t{64} * 1024U, std::byte{0x2A});
            REQUIRE(big_body.bytes(blob).has_value());
            dbus::Header big_hdr{};
            big_hdr.type = dbus::MessageType::signal;
            big_hdr.serial = 2;
            big_hdr.sender = ":1.9";
            big_hdr.path = "/test";
            big_hdr.interface = "org.example.Test";
            big_hdr.member = "Tick";
            const auto big = dbus::build_message(big_hdr, big_body, large_limits);
            REQUIRE(big.has_value());
            REQUIRE(big->bytes.size() > opts.limits.max_message_bytes);

            const std::size_t first_chunk = std::min<std::size_t>(big->bytes.size(), 8192);
            const std::array<int, 1> big_fds{pipe_r.get()};
            send_with_fds(server_fd.get(), std::span{big->bytes}.first(first_chunk), big_fds);
            pipe_r.reset();
            pipe_w.reset();
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            for (std::size_t off = first_chunk; off < big->bytes.size(); off += 8192) {
                const std::size_t len = std::min<std::size_t>(8192, big->bytes.size() - off);
                write_all(server_fd.get(), std::span{big->bytes}.subspan(off, len));
                conn.on_readable();
                CHECK_FALSE(conn.lost());
            }

            const dbus::Message after =
                make_signal(3, ":1.1", "/test", "org.example.Test", "Tick", "after");
            write_all(server_fd.get(), after.bytes);
            conn.on_readable();
        }

        CHECK_FALSE(conn.lost());
        REQUIRE(got.size() == 2);
        CHECK(got[0] == "before");
        CHECK(got[1] == "after");
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }

        // Oversized message whose header itself exceeds 16 KiB (unknown field 99, no fds).
        {
            constexpr std::uint32_t blob_len = 20000;
            constexpr std::uint32_t fields_len = 12 + blob_len;  // 8 B (yv) head + 4 B len + data
            const auto put_u32_le = [](std::vector<std::byte>& buf, std::size_t at,
                                       std::uint32_t value) {
                buf[at] = static_cast<std::byte>(value & 0xFFU);
                buf[at + 1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
                buf[at + 2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
                buf[at + 3] = static_cast<std::byte>((value >> 24U) & 0xFFU);
            };
            std::vector<std::byte> huge_hdr(16 + fields_len + 4, std::byte{0});
            huge_hdr[0] = static_cast<std::byte>('l');
            huge_hdr[1] = std::byte{4};
            huge_hdr[3] = std::byte{1};
            huge_hdr[8] = std::byte{4};  // serial = 4
            put_u32_le(huge_hdr, 12, fields_len);
            huge_hdr[16] = std::byte{99};
            huge_hdr[17] = std::byte{2};
            huge_hdr[18] = static_cast<std::byte>('a');
            huge_hdr[19] = static_cast<std::byte>('y');
            put_u32_le(huge_hdr, 24, blob_len);

            for (std::size_t off = 0; off < huge_hdr.size(); off += 8192) {
                const std::size_t len = std::min<std::size_t>(8192, huge_hdr.size() - off);
                write_all(server_fd.get(), std::span{huge_hdr}.subspan(off, len));
                conn.on_readable();
                CHECK_FALSE(conn.lost());
            }

            const dbus::Message final_sig =
                make_signal(5, ":1.1", "/test", "org.example.Test", "Tick", "after-huge-hdr");
            write_all(server_fd.get(), final_sig.bytes);
            conn.on_readable();
            CHECK_FALSE(conn.lost());
            REQUIRE(got.size() == 3);
            CHECK(got[2] == "after-huge-hdr");
        }
    }

    SUBCASE("message with too many file descriptors is dropped and next fd message succeeds") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        opts.limits.max_fds = 2;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::vector<std::string> got_payloads;
        conn.set_method_call_handler([&](dbus::ReceivedMessage msg) {
            REQUIRE(msg.fds.size() == 1);
            std::array<char, 32> buf{};
            const ssize_t n = ::read(msg.fds[0].get(), buf.data(), buf.size());
            REQUIRE(n > 0);
            got_payloads.emplace_back(buf.data(), static_cast<std::size_t>(n));
        });

        const int fds_before = count_open_fds();
        {
            // Small message with 6 fds (above max_fds == 2 and above 2 * max_fds == 4).
            const dbus::Limits sender_limits{.max_fds = 16};
            std::vector<dbus::UniqueFd> owned;
            std::vector<int> raw_fds;
            dbus::Writer many_body{sender_limits};
            for (int i = 0; i < 6; ++i) {
                std::array<int, 2> p{-1, -1};
                REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
                owned.emplace_back(p[0]);
                owned.emplace_back(p[1]);
                raw_fds.push_back(p[0]);
                REQUIRE(many_body.unix_fd(p[0]).has_value());
            }
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_call;
            hdr.flags = dbus::kNoReplyExpected;
            hdr.serial = 1;
            hdr.path = "/obj";
            hdr.interface = "org.example.Test";
            hdr.member = "TooManyFds";
            const auto bad = dbus::build_message(hdr, many_body, sender_limits);
            REQUIRE(bad.has_value());
            send_with_fds(server_fd.get(), bad->bytes, raw_fds);
            owned.clear();
            raw_fds.clear();
            conn.on_readable();
            CHECK_FALSE(conn.lost());
            CHECK(got_payloads.empty());

            // Multi-chunk message (32 KiB) with 6 fds (triggers early header discard).
            dbus::Writer large_many_body{sender_limits};
            for (int i = 0; i < 6; ++i) {
                std::array<int, 2> p{-1, -1};
                REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
                owned.emplace_back(p[0]);
                owned.emplace_back(p[1]);
                raw_fds.push_back(p[0]);
                REQUIRE(large_many_body.unix_fd(p[0]).has_value());
            }
            const std::vector<std::byte> pad(std::size_t{32} * 1024U, std::byte{0x11});
            REQUIRE(large_many_body.bytes(pad).has_value());
            hdr.serial = 2;
            const auto bad_large = dbus::build_message(hdr, large_many_body, sender_limits);
            REQUIRE(bad_large.has_value());
            const std::size_t first = 8192;
            send_with_fds(server_fd.get(), std::span{bad_large->bytes}.first(first), raw_fds);
            owned.clear();
            raw_fds.clear();
            conn.on_readable();
            for (std::size_t off = first; off < bad_large->bytes.size(); off += 8192) {
                const std::size_t len = std::min<std::size_t>(8192, bad_large->bytes.size() - off);
                write_all(server_fd.get(), std::span{bad_large->bytes}.subspan(off, len));
                conn.on_readable();
            }
            CHECK_FALSE(conn.lost());
            CHECK(got_payloads.empty());

            // Partial prefix (10 B) carrying 6 fds, followed by coalesced tail + valid 1-fd call.
            dbus::Writer split_body{sender_limits};
            for (int i = 0; i < 6; ++i) {
                std::array<int, 2> p{-1, -1};
                REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
                owned.emplace_back(p[0]);
                owned.emplace_back(p[1]);
                raw_fds.push_back(p[0]);
                REQUIRE(split_body.unix_fd(p[0]).has_value());
            }
            hdr.serial = 3;
            hdr.member = "SplitExcess";
            const auto bad_split = dbus::build_message(hdr, split_body, sender_limits);
            REQUIRE(bad_split.has_value());
            send_with_fds(server_fd.get(), std::span{bad_split->bytes}.first(10), raw_fds);
            owned.clear();
            raw_fds.clear();
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            std::array<int, 2> ok_pipe{-1, -1};
            REQUIRE(::pipe2(ok_pipe.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd ok_r{ok_pipe[0]};
            dbus::UniqueFd ok_w{ok_pipe[1]};
            constexpr std::string_view tag = "after-excess-fds";
            REQUIRE(::write(ok_w.get(), tag.data(), tag.size()) ==
                    static_cast<ssize_t>(tag.size()));
            ok_w.reset();

            dbus::Writer ok_body;
            REQUIRE(ok_body.unix_fd(ok_r.get()).has_value());
            hdr.serial = 4;
            hdr.member = "ValidFd";
            const auto good = dbus::build_message(hdr, ok_body);
            REQUIRE(good.has_value());
            std::vector<std::byte> tail_and_good;
            tail_and_good.reserve((bad_split->bytes.size() - 10) + good->bytes.size());
            tail_and_good.insert(tail_and_good.end(), bad_split->bytes.begin() + 10,
                                 bad_split->bytes.end());
            tail_and_good.insert(tail_and_good.end(), good->bytes.begin(), good->bytes.end());
            const std::array<int, 1> good_fds{ok_r.get()};
            send_with_fds(server_fd.get(), tail_and_good, good_fds);
            ok_r.reset();
            conn.on_readable();
        }

        CHECK_FALSE(conn.lost());
        REQUIRE(got_payloads.size() == 1);
        CHECK(got_payloads[0] == "after-excess-fds");
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }
    }

    SUBCASE("coalesced read of tail of message without fds plus message with fd") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::size_t long_size = 0;
        std::string fd_text;
        std::string tail_sig;
        dbus::MatchRule rule;
        rule.path = "/test";
        rule.interface = "org.example.Test";
        REQUIRE(conn.add_match(rule,
                               [&](const dbus::ReceivedMessage& msg) {
                                   if (msg.header().member == "Long") {
                                       CHECK(msg.fds.empty());
                                       auto reader = msg.reader();
                                       auto bytes = reader.bytes();
                                       REQUIRE(bytes.has_value());
                                       long_size = bytes->size();
                                   } else if (msg.header().member == "WithFd") {
                                       REQUIRE(msg.fds.size() == 1);
                                       auto reader = msg.reader();
                                       REQUIRE(reader.unix_fd().value() == 0U);
                                       std::array<char, 32> buf{};
                                       const ssize_t n =
                                           ::read(msg.fds[0].get(), buf.data(), buf.size());
                                       REQUIRE(n > 0);
                                       fd_text.assign(buf.data(), static_cast<std::size_t>(n));
                                   } else if (msg.header().member == "After") {
                                       auto reader = msg.reader();
                                       tail_sig.assign(reader.string().value());
                                   }
                               })
                    .has_value());

        const int fds_before = count_open_fds();
        {
            // M1: 20 KiB signal without fds (> 16 KiB read chunk).
            const std::vector<std::byte> payload(std::size_t{20} * 1024U, std::byte{0x3C});
            dbus::Writer m1_body;
            REQUIRE(m1_body.bytes(payload).has_value());
            dbus::Header m1_hdr{};
            m1_hdr.type = dbus::MessageType::signal;
            m1_hdr.serial = 1;
            m1_hdr.sender = ":1.1";
            m1_hdr.path = "/test";
            m1_hdr.interface = "org.example.Test";
            m1_hdr.member = "Long";
            const auto m1 = dbus::build_message(m1_hdr, m1_body);
            REQUIRE(m1.has_value());
            REQUIRE(m1->bytes.size() > 16384);

            // M2: signal with 1 fd.
            std::array<int, 2> p{-1, -1};
            REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd r{p[0]};
            dbus::UniqueFd w{p[1]};
            constexpr std::string_view secret = "coalesced-fd";
            REQUIRE(::write(w.get(), secret.data(), secret.size()) ==
                    static_cast<ssize_t>(secret.size()));
            w.reset();

            dbus::Writer m2_body;
            REQUIRE(m2_body.unix_fd(r.get()).has_value());
            dbus::Header m2_hdr{};
            m2_hdr.type = dbus::MessageType::signal;
            m2_hdr.serial = 2;
            m2_hdr.sender = ":1.1";
            m2_hdr.path = "/test";
            m2_hdr.interface = "org.example.Test";
            m2_hdr.member = "WithFd";
            const auto m2 = dbus::build_message(m2_hdr, m2_body);
            REQUIRE(m2.has_value());

            // Deliver first 16 KiB of M1, then coalesce tail of M1 + whole M2 in one sendmsg.
            constexpr std::size_t split = 16384;
            write_all(server_fd.get(), std::span{m1->bytes}.first(split));
            conn.on_readable();

            std::vector<std::byte> tail_and_m2;
            tail_and_m2.reserve((m1->bytes.size() - split) + m2->bytes.size());
            tail_and_m2.insert(tail_and_m2.end(),
                               m1->bytes.begin() + static_cast<std::ptrdiff_t>(split),
                               m1->bytes.end());
            tail_and_m2.insert(tail_and_m2.end(), m2->bytes.begin(), m2->bytes.end());
            const std::array<int, 1> m2_fds{r.get()};
            send_with_fds(server_fd.get(), tail_and_m2, m2_fds);
            r.reset();
            conn.on_readable();

            const dbus::Message m3 =
                make_signal(3, ":1.1", "/test", "org.example.Test", "After", "still-alive");
            write_all(server_fd.get(), m3.bytes);
            conn.on_readable();
        }

        CHECK_FALSE(conn.lost());
        CHECK(long_size == std::size_t{20} * 1024U);
        CHECK(fd_text == "coalesced-fd");
        CHECK(tail_sig == "still-alive");
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }
    }

    SUBCASE("malformed headers in valid frames are dropped while connection stays alive") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::vector<std::string> got;
        dbus::MatchRule rule;
        rule.path = "/test";
        rule.interface = "org.example.Test";
        rule.member = "Ok";
        REQUIRE(conn.add_match(rule,
                               [&](const dbus::ReceivedMessage& msg) {
                                   auto reader = msg.reader();
                                   got.emplace_back(reader.string().value());
                               })
                    .has_value());

        const int fds_before = count_open_fds();
        {
            // 1. Missing required PATH field on a signal carrying 1 fd (field code 1 -> 99).
            std::array<int, 2> p{-1, -1};
            REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd r{p[0]};
            dbus::UniqueFd w{p[1]};
            dbus::Writer fd_body;
            REQUIRE(fd_body.unix_fd(r.get()).has_value());
            dbus::Header h{};
            h.type = dbus::MessageType::signal;
            h.serial = 1;
            h.sender = ":1.1";
            h.path = "/test";
            h.interface = "org.example.Test";
            h.member = "MissingPath";
            auto missing_path = dbus::build_message(h, fd_body);
            REQUIRE(missing_path.has_value());
            REQUIRE(missing_path->bytes[16] == std::byte{1});
            missing_path->bytes[16] = std::byte{99};
            REQUIRE_FALSE(dbus::parse_message(missing_path->bytes, 1).has_value());
            const std::array<int, 1> bad_fds{r.get()};
            send_with_fds(server_fd.get(), missing_path->bytes, bad_fds);
            r.reset();
            w.reset();
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            // 2. Non-zero header alignment padding.
            dbus::Header pad_hdr{};
            pad_hdr.type = dbus::MessageType::signal;
            pad_hdr.serial = 2;
            pad_hdr.path = "/test";
            pad_hdr.interface = "org.example.Test";
            pad_hdr.member = "Pad";
            auto bad_pad = dbus::build_message(pad_hdr);
            REQUIRE(bad_pad.has_value());
            bad_pad->bytes.back() = std::byte{0xFF};
            REQUIRE_FALSE(dbus::parse_message(bad_pad->bytes).has_value());
            write_all(server_fd.get(), bad_pad->bytes);
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            // 3. Unknown message type (5) and zero serial in valid frames.
            dbus::Message bad_type =
                make_signal(3, ":1.1", "/test", "org.example.Test", "Ok", "bad-type");
            bad_type.bytes[1] = std::byte{5};
            write_all(server_fd.get(), bad_type.bytes);
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            dbus::Message zero_serial =
                make_signal(4, ":1.1", "/test", "org.example.Test", "Ok", "zero-serial");
            zero_serial.bytes[8] = std::byte{0};
            zero_serial.bytes[9] = std::byte{0};
            zero_serial.bytes[10] = std::byte{0};
            zero_serial.bytes[11] = std::byte{0};
            write_all(server_fd.get(), zero_serial.bytes);
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            // 4. Corrupt variant signature in header fields array (no fds queued).
            dbus::Message bad_fields =
                make_signal(5, ":1.1", "/test", "org.example.Test", "Ok", "bad-fields");
            bad_fields.bytes[18] = static_cast<std::byte>('z');
            REQUIRE_FALSE(dbus::parse_message(bad_fields.bytes).has_value());
            write_all(server_fd.get(), bad_fields.bytes);
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            const dbus::Message after =
                make_signal(6, ":1.1", "/test", "org.example.Test", "Ok", "recovered");
            write_all(server_fd.get(), after.bytes);
            conn.on_readable();
        }

        CHECK_FALSE(conn.lost());
        REQUIRE(got.size() == 1);
        CHECK(got[0] == "recovered");
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }
    }

    SUBCASE("irrecoverable fd mismatch fails connection without leaking fds") {
        // Header claims 1 unix_fd, none delivered.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            dbus::Writer body;
            REQUIRE(body.unix_fd(0).has_value());
            dbus::Header h{};
            h.type = dbus::MessageType::signal;
            h.serial = 1;
            h.path = "/test";
            h.interface = "org.example.Test";
            h.member = "MissingFd";
            const auto msg = dbus::build_message(h, body);
            REQUIRE(msg.has_value());
            write_all(server_fd.get(), msg->bytes);
            conn.on_readable();
            CHECK(conn.lost());
        }

        // Unparseable header fields while an fd is queued: cannot attribute fd.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            const int fds_before = count_open_fds();
            {
                std::array<int, 2> p{-1, -1};
                REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
                dbus::UniqueFd r{p[0]};
                dbus::UniqueFd w{p[1]};

                dbus::Message bad =
                    make_signal(1, ":1.1", "/test", "org.example.Test", "Corrupt", "x");
                bad.bytes[18] = static_cast<std::byte>('z');
                const std::array<int, 1> attached{r.get()};
                send_with_fds(server_fd.get(), bad.bytes, attached);
                r.reset();
                w.reset();
                conn.on_readable();
                CHECK(conn.lost());
            }
            if (fds_before >= 0) {
                CHECK(count_open_fds() <= fds_before);
            }
        }
    }

    SUBCASE(
        "coalesced tail of skipped oversized message plus fd message, oversize with excess fds, "
        "and oversize during Hello") {
        // 1. Coalesced tail of skipped oversized message (no fds) + valid message with 1 fd.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = false;
            opts.limits.max_message_bytes = 512;
            opts.limits.max_fds = 2;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);

            std::vector<std::string> got_fd_tags;
            conn.set_method_call_handler([&](dbus::ReceivedMessage msg) {
                REQUIRE(msg.fds.size() == 1);
                std::array<char, 32> buf{};
                const ssize_t n = ::read(msg.fds[0].get(), buf.data(), buf.size());
                REQUIRE(n > 0);
                got_fd_tags.emplace_back(buf.data(), static_cast<std::size_t>(n));
            });

            const int fds_before = count_open_fds();
            {
                const dbus::Limits big_limits{.max_message_bytes = std::size_t{1} << 20U,
                                              .max_array_bytes = std::size_t{1} << 20U,
                                              .max_fds = 16};
                const std::vector<std::byte> blob(std::size_t{20} * 1024U, std::byte{0x44});
                dbus::Writer big_body{big_limits};
                REQUIRE(big_body.bytes(blob).has_value());
                dbus::Header big_hdr{};
                big_hdr.type = dbus::MessageType::signal;
                big_hdr.serial = 1;
                big_hdr.sender = ":1.9";
                big_hdr.path = "/test";
                big_hdr.interface = "org.example.Test";
                big_hdr.member = "BigNoFd";
                const auto big = dbus::build_message(big_hdr, big_body, big_limits);
                REQUIRE(big.has_value());
                REQUIRE(big->bytes.size() > 16384);

                std::array<int, 2> p{-1, -1};
                REQUIRE(::pipe2(p.data(), O_CLOEXEC) == 0);
                dbus::UniqueFd r{p[0]};
                dbus::UniqueFd w{p[1]};
                constexpr std::string_view tag1 = "after-big-tail";
                REQUIRE(::write(w.get(), tag1.data(), tag1.size()) ==
                        static_cast<ssize_t>(tag1.size()));
                w.reset();

                dbus::Writer ok_body;
                REQUIRE(ok_body.unix_fd(r.get()).has_value());
                dbus::Header ok_hdr{};
                ok_hdr.type = dbus::MessageType::method_call;
                ok_hdr.flags = dbus::kNoReplyExpected;
                ok_hdr.serial = 2;
                ok_hdr.path = "/obj";
                ok_hdr.interface = "org.example.Test";
                ok_hdr.member = "Take";
                const auto ok_msg = dbus::build_message(ok_hdr, ok_body);
                REQUIRE(ok_msg.has_value());

                constexpr std::size_t split = 16384;
                write_all(server_fd.get(), std::span{big->bytes}.first(split));
                conn.on_readable();

                std::vector<std::byte> tail_and_ok;
                tail_and_ok.reserve((big->bytes.size() - split) + ok_msg->bytes.size());
                tail_and_ok.insert(tail_and_ok.end(),
                                   big->bytes.begin() + static_cast<std::ptrdiff_t>(split),
                                   big->bytes.end());
                tail_and_ok.insert(tail_and_ok.end(), ok_msg->bytes.begin(), ok_msg->bytes.end());
                const std::array<int, 1> ok_fds{r.get()};
                send_with_fds(server_fd.get(), tail_and_ok, ok_fds);
                r.reset();
                conn.on_readable();
                CHECK_FALSE(conn.lost());

                // 2. Message exceeding both max_message_bytes (64 KiB) and max_fds (6 > 2).
                std::vector<dbus::UniqueFd> owned;
                std::vector<int> raw_fds;
                dbus::Writer both_body{big_limits};
                for (int i = 0; i < 6; ++i) {
                    std::array<int, 2> bp{-1, -1};
                    REQUIRE(::pipe2(bp.data(), O_CLOEXEC) == 0);
                    owned.emplace_back(bp[0]);
                    owned.emplace_back(bp[1]);
                    raw_fds.push_back(bp[0]);
                    REQUIRE(both_body.unix_fd(bp[0]).has_value());
                }
                const std::vector<std::byte> huge_blob(std::size_t{64} * 1024U, std::byte{0x55});
                REQUIRE(both_body.bytes(huge_blob).has_value());
                big_hdr.serial = 3;
                big_hdr.member = "BigAndManyFds";
                const auto both = dbus::build_message(big_hdr, both_body, big_limits);
                REQUIRE(both.has_value());
                send_with_fds(server_fd.get(), std::span{both->bytes}.first(8192), raw_fds);
                owned.clear();
                raw_fds.clear();
                conn.on_readable();
                for (std::size_t off = 8192; off < both->bytes.size(); off += 8192) {
                    const std::size_t len = std::min<std::size_t>(8192, both->bytes.size() - off);
                    write_all(server_fd.get(), std::span{both->bytes}.subspan(off, len));
                    conn.on_readable();
                }

                std::array<int, 2> p2{-1, -1};
                REQUIRE(::pipe2(p2.data(), O_CLOEXEC) == 0);
                dbus::UniqueFd r2{p2[0]};
                dbus::UniqueFd w2{p2[1]};
                constexpr std::string_view tag2 = "after-both";
                REQUIRE(::write(w2.get(), tag2.data(), tag2.size()) ==
                        static_cast<ssize_t>(tag2.size()));
                w2.reset();
                dbus::Writer ok2_body;
                REQUIRE(ok2_body.unix_fd(r2.get()).has_value());
                ok_hdr.serial = 4;
                const auto ok2_msg = dbus::build_message(ok_hdr, ok2_body);
                REQUIRE(ok2_msg.has_value());
                const std::array<int, 1> ok2_fds{r2.get()};
                send_with_fds(server_fd.get(), ok2_msg->bytes, ok2_fds);
                r2.reset();
                conn.on_readable();
            }

            CHECK_FALSE(conn.lost());
            REQUIRE(got_fd_tags.size() == 2);
            CHECK(got_fd_tags[0] == "after-big-tail");
            CHECK(got_fd_tags[1] == "after-both");
            if (fds_before >= 0) {
                CHECK(count_open_fds() == fds_before);
            }
        }

        // 3. Oversized signal arriving in State::hello before the Hello reply.
        {
            auto [client_fd, server_fd] = make_socketpair();
            dbus::ConnectionOptions opts;
            opts.send_hello = true;
            opts.limits.max_message_bytes = 512;
            auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
            REQUIRE(conn_res.has_value());
            dbus::Connection& conn = **conn_res;
            complete_fake_auth(conn, server_fd.get(), true);
            CHECK(conn.state() == dbus::Connection::State::hello);

            const dbus::Limits big_limits{.max_message_bytes = std::size_t{1} << 20U,
                                          .max_array_bytes = std::size_t{1} << 20U,
                                          .max_fds = 16};
            const std::vector<std::byte> blob(std::size_t{8} * 1024U, std::byte{0x77});
            dbus::Writer big_body{big_limits};
            REQUIRE(big_body.bytes(blob).has_value());
            dbus::Header big_hdr{};
            big_hdr.type = dbus::MessageType::signal;
            big_hdr.serial = 1;
            big_hdr.sender = ":1.99";
            big_hdr.path = "/test";
            big_hdr.interface = "org.example.Test";
            big_hdr.member = "PreHello";
            const auto big = dbus::build_message(big_hdr, big_body, big_limits);
            REQUIRE(big.has_value());
            write_all(server_fd.get(), big->bytes);
            conn.on_readable();
            CHECK(conn.state() == dbus::Connection::State::hello);

            dbus::Writer hello_reply_body;
            REQUIRE(hello_reply_body.string(":1.42").has_value());
            dbus::Header reply_hdr{};
            reply_hdr.type = dbus::MessageType::method_return;
            reply_hdr.serial = 2;
            reply_hdr.reply_serial = 1;
            reply_hdr.sender = kBusService;
            const auto hello_reply = dbus::build_message(reply_hdr, hello_reply_body);
            REQUIRE(hello_reply.has_value());
            write_all(server_fd.get(), hello_reply->bytes);
            conn.on_readable();

            CHECK(conn.ready());
            CHECK(conn.unique_name() == ":1.42");
        }
    }

    SUBCASE(
        "oversized header >16 KiB with long PATH, complex as and a{sv} unknown fields, and fds") {
        auto [client_fd, server_fd] = make_socketpair();
        dbus::ConnectionOptions opts;
        opts.send_hello = false;
        opts.limits.max_message_bytes = 512;
        opts.limits.max_array_bytes = 512;
        auto conn_res = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn_res.has_value());
        dbus::Connection& conn = **conn_res;
        complete_fake_auth(conn, server_fd.get(), true);

        std::vector<std::string> got_fd_tags;
        conn.set_method_call_handler([&](dbus::ReceivedMessage msg) {
            REQUIRE(msg.fds.size() == 1);
            std::array<char, 32> buf{};
            const ssize_t n = ::read(msg.fds[0].get(), buf.data(), buf.size());
            REQUIRE(n > 0);
            got_fd_tags.emplace_back(buf.data(), static_cast<std::size_t>(n));
        });

        const int fds_before = count_open_fds();
        {
            const dbus::Limits big_limits{.max_message_bytes = std::size_t{1} << 20U,
                                          .max_array_bytes = std::size_t{1} << 20U,
                                          .max_fds = 16};
            // Build a >38 KiB header with a long PATH, unknown `as` and `a{sv}` fields, and
            // UNIX_FDS = 2 placed last so the streaming scanner must traverse all of them.
            dbus::Writer head{big_limits};
            REQUIRE(head.byte(static_cast<std::uint8_t>('l')).has_value());
            REQUIRE(head.byte(static_cast<std::uint8_t>(dbus::MessageType::signal)).has_value());
            REQUIRE(head.byte(0).has_value());
            REQUIRE(head.byte(dbus::kProtocolVersion).has_value());
            REQUIRE(head.uint32(0).has_value());   // body_length
            REQUIRE(head.uint32(10).has_value());  // serial
            REQUIRE(head.open_array("(yv)").has_value());

            // Field 1: PATH (> 18 KiB)
            const std::string long_path = "/p/" + std::string(18000, 'a');
            REQUIRE(head.open_struct().has_value());
            REQUIRE(head.byte(1).has_value());
            REQUIRE(head.open_variant("o").has_value());
            REQUIRE(head.object_path(long_path).has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());

            // Field 99: unknown `as` (> 20 KiB)
            REQUIRE(head.open_struct().has_value());
            REQUIRE(head.byte(99).has_value());
            REQUIRE(head.open_variant("as").has_value());
            REQUIRE(head.open_array("s").has_value());
            const std::string elem(500, 'x');
            for (int i = 0; i < 40; ++i) {
                REQUIRE(head.string(elem).has_value());
            }
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());

            // Field 100: unknown `a{sv}` with nested struct variant and byte array
            REQUIRE(head.open_struct().has_value());
            REQUIRE(head.byte(100).has_value());
            REQUIRE(head.open_variant("a{sv}").has_value());
            REQUIRE(head.open_array("{sv}").has_value());
            REQUIRE(head.open_dict_entry().has_value());
            REQUIRE(head.string("nested").has_value());
            REQUIRE(head.open_variant("(us)").has_value());
            REQUIRE(head.open_struct().has_value());
            REQUIRE(head.uint32(7).has_value());
            REQUIRE(head.string("deep").has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.open_dict_entry().has_value());
            REQUIRE(head.string("raw").has_value());
            REQUIRE(head.open_variant("ay").has_value());
            const std::vector<std::byte> raw_bytes(100, std::byte{0xAB});
            REQUIRE(head.bytes(raw_bytes).has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());

            // Field 9: UNIX_FDS = 2 placed after all large fields
            REQUIRE(head.open_struct().has_value());
            REQUIRE(head.byte(9).has_value());
            REQUIRE(head.open_variant("u").has_value());
            REQUIRE(head.uint32(2).has_value());
            REQUIRE(head.close().has_value());
            REQUIRE(head.close().has_value());

            REQUIRE(head.close().has_value());  // a(yv)
            REQUIRE(head.finish().has_value());

            std::vector<std::byte> wire_msg(head.data().begin(), head.data().end());
            while (wire_msg.size() % 8 != 0) {
                wire_msg.push_back(std::byte{0});
            }
            REQUIRE(wire_msg.size() > 38000);

            std::array<int, 2> p1{-1, -1};
            std::array<int, 2> p2{-1, -1};
            REQUIRE(::pipe2(p1.data(), O_CLOEXEC) == 0);
            REQUIRE(::pipe2(p2.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd r1{p1[0]};
            dbus::UniqueFd w1{p1[1]};
            dbus::UniqueFd r2{p2[0]};
            dbus::UniqueFd w2{p2[1]};

            // Send first chunk with the 2 fds, middle in odd-sized chunks, and coalesce the final
            // tail with a valid 1-fd message to test both fd closing and stream synchronization.
            constexpr std::size_t step = 3997;
            const std::array<int, 2> skipped_fds{r1.get(), r2.get()};
            send_with_fds(server_fd.get(), std::span{wire_msg}.first(step), skipped_fds);
            r1.reset();
            w1.reset();
            r2.reset();
            w2.reset();
            conn.on_readable();
            CHECK_FALSE(conn.lost());

            std::size_t off = step;
            while (wire_msg.size() - off > step) {
                write_all(server_fd.get(), std::span{wire_msg}.subspan(off, step));
                conn.on_readable();
                CHECK_FALSE(conn.lost());
                off += step;
            }

            std::array<int, 2> ok_p{-1, -1};
            REQUIRE(::pipe2(ok_p.data(), O_CLOEXEC) == 0);
            dbus::UniqueFd ok_r{ok_p[0]};
            dbus::UniqueFd ok_w{ok_p[1]};
            constexpr std::string_view tag = "after-complex-hdr";
            REQUIRE(::write(ok_w.get(), tag.data(), tag.size()) ==
                    static_cast<ssize_t>(tag.size()));
            ok_w.reset();

            dbus::Writer ok_body;
            REQUIRE(ok_body.unix_fd(ok_r.get()).has_value());
            dbus::Header ok_hdr{};
            ok_hdr.type = dbus::MessageType::method_call;
            ok_hdr.flags = dbus::kNoReplyExpected;
            ok_hdr.serial = 11;
            ok_hdr.path = "/obj";
            ok_hdr.interface = "org.example.Test";
            ok_hdr.member = "AfterHuge";
            const auto ok_msg = dbus::build_message(ok_hdr, ok_body);
            REQUIRE(ok_msg.has_value());

            std::vector<std::byte> tail_and_ok;
            tail_and_ok.reserve((wire_msg.size() - off) + ok_msg->bytes.size());
            tail_and_ok.insert(tail_and_ok.end(),
                               wire_msg.begin() + static_cast<std::ptrdiff_t>(off), wire_msg.end());
            tail_and_ok.insert(tail_and_ok.end(), ok_msg->bytes.begin(), ok_msg->bytes.end());
            const std::array<int, 1> ok_fds{ok_r.get()};
            send_with_fds(server_fd.get(), tail_and_ok, ok_fds);
            ok_r.reset();
            conn.on_readable();
        }

        CHECK_FALSE(conn.lost());
        REQUIRE(got_fd_tags.size() == 1);
        CHECK(got_fd_tags[0] == "after-complex-hdr");
        if (fds_before >= 0) {
            CHECK(count_open_fds() == fds_before);
        }
    }
}
