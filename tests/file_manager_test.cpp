// org.freedesktop.FileManager1 (issue #16): the arguments nordend gets, untrusted caller limits,
// the service on a private bus with a made-up program in place of nordend, and the user's service
// file.
#include "nordend/portal/file_manager.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <dirent.h>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/desktop_entry.hpp"
#include "nordend/platform/file_manager_config.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

namespace dbus = nordend::platform::dbus;
namespace portal = nordend::portal;
namespace platform = nordend::platform;
using nordend::core::EventLoop;
using nordend::platform::DbusLoop;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using Strings = std::vector<std::string>;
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

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in{path};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

dbus::Writer build_show_body(const Strings& uris, std::string_view token) {
    dbus::Writer w;
    REQUIRE(w.open_array("s").has_value());
    for (const std::string& uri : uris) {
        REQUIRE(w.string(uri).has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.string(token).has_value());
    return w;
}

std::expected<portal::ParsedShowCall, dbus::Error> parse_show(const Strings& uris,
                                                              std::string_view token) {
    const dbus::Writer body = build_show_body(uris, token);
    dbus::Header hdr{};
    hdr.type = dbus::MessageType::method_call;
    hdr.serial = 1;
    hdr.path = portal::kFileManagerPath;
    hdr.interface = portal::kFileManagerInterface;
    hdr.member = "ShowItems";
    auto built = dbus::build_message(hdr, body);
    REQUIRE(built.has_value());
    auto parsed = dbus::parse_message(built->bytes);
    REQUIRE(parsed.has_value());
    return portal::parse_show_call(*parsed);
}

// The records the made-up nordend has written to the end (the "token=" line comes last), sorted.
std::vector<std::string> finished_records(const std::filesystem::path& calls) {
    std::vector<std::string> records;
    for (const auto& entry : std::filesystem::directory_iterator{calls}) {
        std::string record = read_file(entry.path());
        if (record.contains("token=") && record.ends_with('\n')) {
            records.push_back(std::move(record));
        }
    }
    std::ranges::sort(records);
    return records;
}

}  // namespace

TEST_CASE("file manager: the arguments for nordend, local files only, in their order") {
    using portal::Show;
    CHECK(portal::show_arguments(Show::items, {"file:///home/u/Downloads/a%20b.zip"}) ==
          Strings{"--reveal", "--", "/home/u/Downloads/a b.zip"});
    CHECK(portal::show_arguments(Show::properties, {"file:///a", "file://localhost/b/c"}) ==
          Strings{"--properties", "--", "/a", "/b/c"});
    CHECK(portal::show_arguments(Show::folders, {"file:///srv/photos/"}) ==
          Strings{"--", "/srv/photos"});
    // Another host, another scheme, a relative path: left out; nothing left: nothing to start.
    CHECK(portal::show_arguments(Show::items, {"sftp://host/a", "file://host/a", "a.txt"}).empty());
    CHECK(portal::show_arguments(Show::items, {}).empty());
    CHECK(portal::show_arguments(Show::items, {"https://x/y", "file:///-dash"}) ==
          Strings{"--reveal", "--", "/-dash"});
}

TEST_CASE("file manager: parse_show_call enforces untrusted caller limits") {
    const auto ok = parse_show({"file:///tmp/a"}, "TOKEN-1");
    REQUIRE(ok.has_value());
    CHECK(ok->uris == Strings{"file:///tmp/a"});
    CHECK(ok->startup_id == "TOKEN-1");

    Strings too_many;
    too_many.reserve(portal::kMaxShowUris + 1);
    for (std::size_t i = 0; i <= portal::kMaxShowUris; ++i) {
        too_many.emplace_back("file:///a");
    }
    CHECK_FALSE(parse_show(too_many, ""));
    CHECK_FALSE(parse_show({"file:///" + std::string(portal::kMaxUriBytes, 'x')}, ""));
    CHECK_FALSE(parse_show({}, std::string(portal::kMaxStartupIdBytes + 1, 't')));
    CHECK_FALSE(parse_show({}, "bad\nline"));
}

TEST_CASE("file manager: argv_bytes and argv_fits enforce total and per-argument budgets") {
    CHECK(portal::argv_budget() >= portal::kFallbackArgvBudget / 2);

    // Empty lists still account for the terminating null pointers of argv[] and envp[].
    CHECK(portal::argv_bytes({}, {}) == 2 * sizeof(char*));
    CHECK(portal::argv_fits({}, {}, portal::kFallbackArgvBudget));
    CHECK(portal::argv_fits({}, {}));

    // Fitting list and exact boundary.
    const Strings argv{"/usr/bin/nordend", "--reveal", "--", "/tmp/a.txt"};
    const Strings env{"PATH=/usr/bin", "XDG_ACTIVATION_TOKEN=tok"};
    std::size_t expected = 2 * sizeof(char*);
    for (const std::string& s : argv) {
        expected += s.size() + 1 + sizeof(char*);
    }
    for (const std::string& s : env) {
        expected += s.size() + 1 + sizeof(char*);
    }
    CHECK(portal::argv_bytes(argv, env) == expected);
    CHECK(portal::argv_fits(argv, env, expected));
    CHECK(portal::argv_fits(argv, env));
    CHECK_FALSE(portal::argv_fits(argv, env, expected - 1));

    // Combined argv + env exceeding budget, including env-heavy cases.
    Strings many_args;
    many_args.reserve(34);
    many_args.emplace_back("/usr/bin/nordend");
    many_args.emplace_back("--");
    for (std::size_t i = 0; i < 32; ++i) {
        many_args.emplace_back("/" + std::string(4095, 'p'));
    }
    CHECK_FALSE(portal::argv_fits(many_args, {}, portal::kFallbackArgvBudget));

    Strings large_env;
    large_env.reserve(32);
    for (std::size_t i = 0; i < 32; ++i) {
        large_env.emplace_back("V=" + std::string(4094, 'e'));
    }
    CHECK_FALSE(portal::argv_fits(argv, large_env, portal::kFallbackArgvBudget));

    // Single argument or env entry past Linux MAX_ARG_STRLEN (128 KiB including NUL) fails even
    // when the total budget is much larger.
    const std::size_t large_budget = std::size_t{4} << 20U;
    CHECK(portal::argv_fits({"/usr/bin/nordend", std::string(portal::kMaxSingleArgBytes - 1, 'a')},
                            {}, large_budget));
    CHECK_FALSE(portal::argv_fits(
        {"/usr/bin/nordend", std::string(portal::kMaxSingleArgBytes, 'a')}, {}, large_budget));
    CHECK_FALSE(portal::argv_fits(
        {"/usr/bin/nordend", std::string(portal::kMaxSingleArgBytes + 1, 'a')}, {}, large_budget));
    CHECK_FALSE(portal::argv_fits({"/usr/bin/nordend"},
                                  {"BIG=" + std::string(portal::kMaxSingleArgBytes, 'v')},
                                  large_budget));
}

TEST_CASE("file manager: on the bus, each call answers at once and starts nordend once") {
    const int fds_before = count_open_fds();
    {
        TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        // The made-up nordend: its arguments and its activation token, one line each, in a file of
        // its own named by its pid, so two started at once can't mix their lines (bash, /bin/sh on
        // some systems, writes them one at a time).
        const std::filesystem::path calls = dir.path / "calls";
        std::filesystem::create_directory(calls);
        const std::filesystem::path program = dir.path / "nordend";
        {
            std::ofstream out{program};
            out << R"(#!/bin/sh
printf '%s\n' "$@" "token=$XDG_ACTIVATION_TOKEN" > ')"
                << calls.string() << "'/$$\n";
        }
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);

        EventLoop loop;
        const dbus::Address address{
            .kind = dbus::AddressKind::unix_path,
            .target = socket.string(),
            .guid = {},
        };
        auto svc = dbus::Connection::connect(address);
        REQUIRE(svc.has_value());
        std::unique_ptr<dbus::Connection> service = std::move(*svc);
        DbusLoop service_bus{loop, *service, "service"};
        dbus::ObjectServer server{*service, [&service_bus] { service_bus.sync(); }};
        portal::FileManager manager{loop, server, program};
        bool idle = false;
        // Long enough that a slow machine starting three scripts is not taken for idleness.
        manager.set_idle_handler(1s, [&idle] { idle = true; });
        const auto acquired =
            dbus::request_name(*service, portal::kFileManagerName, dbus::kRequestNameDoNotQueue,
                               dbus::Connection::Clock::now() + 5s);
        REQUIRE(acquired.has_value());
        REQUIRE(dbus::is_name_acquired(*acquired));
        service_bus.sync();

        auto cli = dbus::Connection::connect(address);
        REQUIRE(cli.has_value());
        std::unique_ptr<dbus::Connection> client = std::move(*cli);
        DbusLoop client_bus{loop, *client, "client"};

        const auto call = [&](std::string_view method, const Strings& uris,
                              std::string_view token) {
            auto replied = std::make_shared<std::optional<bool>>();
            const dbus::Writer body = build_show_body(uris, token);
            const dbus::CallParams params{
                .destination = portal::kFileManagerName,
                .path = portal::kFileManagerPath,
                .interface = portal::kFileManagerInterface,
                .member = method,
            };
            REQUIRE(client
                        ->call(params, body,
                               [replied](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                   *replied = r.has_value();
                               })
                        .has_value());
            client_bus.sync();
            return replied;
        };

        const auto items = call("ShowItems", {"file:///tmp/a%20b.zip"}, "TOKEN-1");
        REQUIRE(run_until(loop, [&] { return items->has_value() && manager.started() == 1; }));
        CHECK(items->value_or(false));
        const auto folders = call("ShowFolders", {"file:///tmp"}, "");
        const auto properties = call("ShowItemProperties", {"file:///etc/hostname"}, "TOKEN-2");
        const auto nothing = call("ShowItems", {"https://example.org/a"}, "");
        REQUIRE(run_until(loop, [&] {
            return folders->has_value() && properties->has_value() && nothing->has_value() &&
                   manager.started() == 3 &&
                   finished_records(calls).size() == 3;  // every start has written
        }));
        CHECK(nothing->value_or(false));  // answered, nothing started
        // Each start's record (ending with its token), in whichever order they came.
        std::vector<std::string> expected{"--reveal\n--\n/tmp/a b.zip\ntoken=TOKEN-1\n",
                                          "--\n/tmp\ntoken=\n",
                                          "--properties\n--\n/etc/hostname\ntoken=TOKEN-2\n"};
        std::ranges::sort(expected);
        CHECK(finished_records(calls) == expected);
        CHECK_FALSE(idle);
        REQUIRE(run_until(loop, [&] { return idle; }));  // and gone when nothing more is asked

        // Invalid arguments on the bus return InvalidArgs without launching anything.
        bool bad_done = false;
        std::string bad_error;
        const dbus::Writer bad_body = build_show_body({"file:///tmp"}, "bad\nline");
        const dbus::CallParams bad_params{
            .destination = portal::kFileManagerName,
            .path = portal::kFileManagerPath,
            .interface = portal::kFileManagerInterface,
            .member = "ShowItems",
        };
        REQUIRE(client
                    ->call(bad_params, bad_body,
                           [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               bad_done = true;
                               if (!reply) {
                                   bad_error = reply.error().name;
                               }
                           })
                    .has_value());
        client_bus.sync();
        REQUIRE(run_until(loop, [&] { return bad_done; }));
        CHECK(bad_error == "org.freedesktop.DBus.Error.InvalidArgs");
        CHECK(manager.started() == 3);

        service->set_lost_handler({});
        service->close();
        client->set_lost_handler({});
        client->close();
    }
    const int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before);
    }
}

TEST_CASE("file manager: concurrent launch cap rejects calls past kMaxPendingLaunches") {
    const int fds_before = count_open_fds();
    {
        TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const std::filesystem::path hold = dir.path / "hold";
        {
            std::ofstream lock{hold};
            lock << "wait\n";
        }
        const std::filesystem::path program = dir.path / "nordend-hold";
        {
            std::ofstream out{program};
            out << "#!/bin/sh\n"
                << "i=0\n"
                << "while [ -f '" << hold.string() << "' ] && [ \"$i\" -lt 100 ]; do\n"
                << "  sleep 0.05\n"
                << "  i=$((i + 1))\n"
                << "done\n";
        }
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);

        EventLoop loop;
        const dbus::Address address{
            .kind = dbus::AddressKind::unix_path,
            .target = socket.string(),
            .guid = {},
        };
        auto svc = dbus::Connection::connect(address);
        REQUIRE(svc.has_value());
        std::unique_ptr<dbus::Connection> service = std::move(*svc);
        DbusLoop service_bus{loop, *service, "service"};
        dbus::ObjectServer server{*service, [&service_bus] { service_bus.sync(); }};
        portal::FileManager manager{loop, server, program};

        const auto acquired =
            dbus::request_name(*service, portal::kFileManagerName, dbus::kRequestNameDoNotQueue,
                               dbus::Connection::Clock::now() + 5s);
        REQUIRE(acquired.has_value());
        REQUIRE(dbus::is_name_acquired(*acquired));
        service_bus.sync();

        auto cli = dbus::Connection::connect(address);
        REQUIRE(cli.has_value());
        std::unique_ptr<dbus::Connection> client = std::move(*cli);
        DbusLoop client_bus{loop, *client, "client"};

        struct CallOutcome {
            bool done{false};
            bool ok{false};
            std::string error_name;
        };

        const auto send_show = [&] {
            auto outcome = std::make_shared<CallOutcome>();
            const dbus::Writer body = build_show_body({"file:///tmp"}, "");
            const dbus::CallParams params{
                .destination = portal::kFileManagerName,
                .path = portal::kFileManagerPath,
                .interface = portal::kFileManagerInterface,
                .member = "ShowFolders",
            };
            REQUIRE(client
                        ->call(params, body,
                               [outcome](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                   outcome->done = true;
                                   outcome->ok = r.has_value();
                                   if (!r) {
                                       outcome->error_name = r.error().name;
                                   }
                               })
                        .has_value());
            client_bus.sync();
            return outcome;
        };

        std::vector<std::shared_ptr<CallOutcome>> initial;
        initial.reserve(portal::kMaxPendingLaunches);
        for (std::size_t i = 0; i < portal::kMaxPendingLaunches; ++i) {
            initial.push_back(send_show());
        }
        REQUIRE(run_until(loop, [&] {
            return manager.started() == portal::kMaxPendingLaunches &&
                   std::ranges::all_of(initial, [](const auto& o) { return o->done; });
        }));
        for (const auto& outcome : initial) {
            CHECK(outcome->ok);
        }

        const auto overflow = send_show();
        REQUIRE(run_until(loop, [&] { return overflow->done; }));
        CHECK_FALSE(overflow->ok);
        CHECK(overflow->error_name == "org.freedesktop.DBus.Error.LimitsExceeded");
        CHECK(manager.started() == portal::kMaxPendingLaunches);

        // Remove the hold file so every launched helper exits cleanly right away.
        std::filesystem::remove(hold);
        service->set_lost_handler({});
        service->close();
        client->set_lost_handler({});
        client->close();
    }
    const int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before);
    }
}

TEST_CASE("file manager: ShowItems over argv budget returns LimitsExceeded without launching") {
    const std::size_t budget = portal::argv_budget();
    const std::string long_uri = "file:///" + std::string(portal::kMaxUriBytes - 8, 'a');
    REQUIRE(long_uri.size() == portal::kMaxUriBytes);
    const std::size_t per_arg = (portal::kMaxUriBytes - 7) + 1 + sizeof(char*);
    const std::size_t needed = (budget / per_arg) + 2;
    if (needed > portal::kMaxShowUris) {
        MESSAGE("argv_budget exceeds kMaxShowUris * kMaxUriBytes: skipped");
        return;
    }

    const int fds_before = count_open_fds();
    {
        TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const std::filesystem::path calls = dir.path / "calls";
        std::filesystem::create_directory(calls);
        const std::filesystem::path program = dir.path / "nordend";
        {
            std::ofstream out{program};
            out << R"(#!/bin/sh
printf '%s\n' "$@" "token=$XDG_ACTIVATION_TOKEN" > ')"
                << calls.string() << "'/$$\n";
        }
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);

        EventLoop loop;
        const dbus::Address address{
            .kind = dbus::AddressKind::unix_path,
            .target = socket.string(),
            .guid = {},
        };
        auto svc = dbus::Connection::connect(address);
        REQUIRE(svc.has_value());
        std::unique_ptr<dbus::Connection> service = std::move(*svc);
        DbusLoop service_bus{loop, *service, "service"};
        dbus::ObjectServer server{*service, [&service_bus] { service_bus.sync(); }};
        portal::FileManager manager{loop, server, program};

        const auto acquired =
            dbus::request_name(*service, portal::kFileManagerName, dbus::kRequestNameDoNotQueue,
                               dbus::Connection::Clock::now() + 5s);
        REQUIRE(acquired.has_value());
        REQUIRE(dbus::is_name_acquired(*acquired));
        service_bus.sync();

        auto cli = dbus::Connection::connect(address);
        REQUIRE(cli.has_value());
        std::unique_ptr<dbus::Connection> client = std::move(*cli);
        DbusLoop client_bus{loop, *client, "client"};

        struct CallOutcome {
            bool done{false};
            bool ok{false};
            std::string error_name;
            std::string error_message;
        };

        const auto send_items = [&](const Strings& uris, std::string_view token) {
            auto outcome = std::make_shared<CallOutcome>();
            const dbus::Writer body = build_show_body(uris, token);
            const dbus::CallParams params{
                .destination = portal::kFileManagerName,
                .path = portal::kFileManagerPath,
                .interface = portal::kFileManagerInterface,
                .member = "ShowItems",
            };
            REQUIRE(client
                        ->call(params, body,
                               [outcome](std::expected<dbus::ReceivedMessage, dbus::CallError> r) {
                                   outcome->done = true;
                                   outcome->ok = r.has_value();
                                   if (!r) {
                                       outcome->error_name = r.error().name;
                                       outcome->error_message = r.error().message;
                                   }
                               })
                        .has_value());
            client_bus.sync();
            return outcome;
        };

        Strings oversized;
        oversized.reserve(needed);
        for (std::size_t i = 0; i < needed; ++i) {
            oversized.push_back(long_uri);
        }
        const auto overflow = send_items(oversized, "");
        REQUIRE(run_until(loop, [&] { return overflow->done; }));
        CHECK_FALSE(overflow->ok);
        CHECK(overflow->error_name == "org.freedesktop.DBus.Error.LimitsExceeded");
        CHECK(overflow->error_message == "too many files");
        CHECK(manager.started() == 0);
        CHECK(finished_records(calls).empty());

        const auto normal = send_items({"file:///tmp/ok.txt"}, "TOKEN-OK");
        REQUIRE(run_until(loop, [&] {
            return normal->done && manager.started() == 1 && finished_records(calls).size() == 1;
        }));
        CHECK(normal->ok);
        CHECK(finished_records(calls) == Strings{"--reveal\n--\n/tmp/ok.txt\ntoken=TOKEN-OK\n"});

        service->set_lost_handler({});
        service->close();
        client->set_lost_handler({});
        client->close();
    }
    const int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before);
    }
}

TEST_CASE("file manager: the service file is written, said, and removed only when ours") {
    TempDir dir;
    platform::Environment environment;
    environment.data_dirs = {dir.path / "share", "/usr/share"};
    const std::filesystem::path service = platform::file_manager_service_path(environment);
    CHECK(service == dir.path / "share/dbus-1/services/org.freedesktop.FileManager1.service");

    const std::string text = platform::file_manager_service("/usr/libexec/nordend/nordend-portal");
    CHECK(platform::is_ours(text));
    CHECK(text.find("Name=org.freedesktop.FileManager1\n") != std::string::npos);
    CHECK(text.find("Exec=/usr/libexec/nordend/nordend-portal --file-manager1\n") !=
          std::string::npos);
    CHECK(platform::file_manager_service("/home/a b/libexec/nordend/nordend-portal")
              .find("Exec=\"/home/a b/libexec/nordend/nordend-portal\" --file-manager1") !=
          std::string::npos);

    // Set: written; who holds the name now and what opens folders are said.
    auto change =
        platform::set_file_manager(environment, "/p/nordend-portal", "thunar", "thunar.desktop");
    CHECK(change.ok);
    CHECK(read_file(service) == platform::file_manager_service("/p/nordend-portal"));
    CHECK(change.message.find("thunar holds org.freedesktop.FileManager1") != std::string::npos);
    CHECK(change.message.find("Folders open with thunar.desktop") != std::string::npos);
    change = platform::set_file_manager(environment, "/p/nordend-portal", "", "nordend.desktop");
    CHECK(change.ok);
    CHECK(change.message.find("holds") == std::string::npos);
    CHECK(change.message.find("Folders open with") == std::string::npos);

    // Unset: ours goes; another program's stays, whether setting or unsetting.
    change = platform::unset_file_manager(environment);
    CHECK(change.ok);
    CHECK_FALSE(std::filesystem::exists(service));
    CHECK(platform::unset_file_manager(environment).message ==
          "Nordend was not set to answer \"Show in Folder\".\n");
    static_cast<void>(dir.write("share/dbus-1/services/org.freedesktop.FileManager1.service",
                                "[D-BUS Service]\nName=org.freedesktop.FileManager1\n"
                                "Exec=/usr/bin/thunar --daemon\n"));
    CHECK_FALSE(platform::set_file_manager(environment, "/p/nordend-portal", "", "").ok);
    CHECK(platform::unset_file_manager(environment).message.find("another program's") !=
          std::string::npos);
    CHECK(std::filesystem::exists(service));
}

TEST_CASE("path_from_uri: local file URIs only, decoded and normalized") {
    using nordend::core::path_from_uri;
    CHECK(path_from_uri("file:///a%20b/c") == std::filesystem::path{"/a b/c"});
    CHECK(path_from_uri("FILE://localhost/x/./y/") == std::filesystem::path{"/x/y"});
    CHECK(path_from_uri("file://LOCALHOST/x/y") == std::filesystem::path{"/x/y"});
    std::array<char, 256> host_buf{};
    if (::gethostname(host_buf.data(), host_buf.size() - 1) == 0 && host_buf[0] != '\0') {
        const std::string host{host_buf.data()};
        std::string upper = host;
        for (char& c : upper) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            }
        }
        CHECK(path_from_uri("file://" + host + "/x/y") == std::filesystem::path{"/x/y"});
        CHECK(path_from_uri("file://" + upper + "/x/y") == std::filesystem::path{"/x/y"});
        CHECK_FALSE(path_from_uri("file://" + host + "-other/x"));
    }
    CHECK_FALSE(path_from_uri("file://other/x"));
    CHECK_FALSE(path_from_uri("http://x/y"));
    CHECK_FALSE(path_from_uri("file:///a%00b"));
}
