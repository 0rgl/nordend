// Unit and private-bus tests for CLI activation flags, org.freedesktop.Application client/server,
// URI validation, RequestName queueing, and Browser tab opening/switching (0.17.0 PR 7).
#include "nordend/platform/application.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "cli.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/views/browser.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace app = nordend::app;
namespace dbus = nordend::platform::dbus;
namespace platform = nordend::platform;
using nordend::core::EventLoop;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using nordend::ui::CursorShape;
using nordend::views::Browser;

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

bool run_loop_until(EventLoop& loop, const std::function<bool()>& done,
                    std::chrono::milliseconds limit = 5000ms) {
    if (done()) {
        return true;
    }
    const auto poll_id = loop.add_timer(5ms, 5ms, [&] {
        if (done()) {
            loop.quit(0);
        }
    });
    const auto stop_id = loop.add_timer(limit, 0ms, [&] { loop.quit(1); });
    loop.run();
    loop.remove(poll_id);
    loop.remove(stop_id);
    return done();
}

std::expected<app::CliArgs, std::string> parse(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> list{args};
    return app::parse_args(list);
}

dbus::ReceivedMessage make_message(std::string_view member, const dbus::Writer& body) {
    dbus::Header header{};
    header.type = dbus::MessageType::method_call;
    header.serial = 1;
    header.path = platform::kApplicationPath;
    header.interface = platform::kApplicationInterface;
    header.member = member;
    header.sender = ":1.99";

    auto built = dbus::build_message(header, body);
    REQUIRE(built.has_value());

    dbus::ReceivedMessage msg;
    msg.bytes.assign(built->bytes.begin(), built->bytes.end());
    auto parsed = dbus::parse_message(msg.bytes);
    REQUIRE(parsed.has_value());
    msg.view = *parsed;
    return msg;
}

void write_empty_platform_data(dbus::Writer& body) {
    REQUIRE(body.open_array("{sv}").has_value());
    REQUIRE(body.close().has_value());
}

void write_token_platform_data(dbus::Writer& body, std::string_view key, std::string_view value) {
    REQUIRE(body.open_array("{sv}").has_value());
    REQUIRE(body.open_dict_entry().has_value());
    REQUIRE(body.string(key).has_value());
    REQUIRE(body.open_variant("s").has_value());
    REQUIRE(body.string(value).has_value());
    REQUIRE(body.close().has_value());
    REQUIRE(body.close().has_value());
    REQUIRE(body.close().has_value());
}

}  // namespace

TEST_CASE("cli: --activate, --new-window, and valid combinations") {
    {
        const auto args = parse({});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::window);
        CHECK_FALSE(args->activate);
        CHECK_FALSE(args->new_window);
        CHECK(args->start_dir.empty());
    }
    {
        const auto args = parse({"--activate"});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::window);
        CHECK(args->activate);
        CHECK_FALSE(args->new_window);
        CHECK(args->start_dir.empty());
    }
    {
        const auto args = parse({"--activate", "/tmp/photos"});
        REQUIRE(args.has_value());
        CHECK(args->activate);
        CHECK(args->start_dir == "/tmp/photos");
    }
    {
        const auto args = parse({"--config", "/tmp/c.toml", "--activate", "--", "-dash"});
        REQUIRE(args.has_value());
        CHECK(args->activate);
        CHECK(args->config_path == "/tmp/c.toml");
        CHECK(args->start_dir == "-dash");
    }
    CHECK_FALSE(parse({"--config", "/tmp/dir/"}).has_value());
    CHECK_FALSE(parse({"--config", "/"}).has_value());
    CHECK_FALSE(parse({"--config", ""}).has_value());
    CHECK_FALSE(parse({"--config", "."}).has_value());
    CHECK_FALSE(parse({"--config", ".."}).has_value());
    CHECK_FALSE(parse({"--config", "/tmp/dir/."}).has_value());
    CHECK_FALSE(parse({"--config", "/tmp/dir/.."}).has_value());
    {
        const auto args = parse({"--new-window", "/tmp"});
        REQUIRE(args.has_value());
        CHECK(args->new_window);
        CHECK_FALSE(args->activate);
        CHECK(args->start_dir == "/tmp");
    }
}

TEST_CASE("cli: --activate and --new-window reject conflicting modes and options") {
    CHECK_FALSE(parse({"--activate", "--new-window"}).has_value());
    CHECK_FALSE(parse({"--new-window", "--activate"}).has_value());

    const std::array<std::vector<std::string_view>, 16> conflicts{{
        {"--pick"},
        {"--pick", "--save"},
        {"--save"},
        {"--current-filter", "0"},
        {"--title", ""},
        {"--parent", ""},
        {"--name", ""},
        {"--reveal", "/tmp/a"},
        {"--properties", "/tmp/a"},
        {"--test-scene"},
        {"--check-config"},
        {"--version"},
        {"--about"},
        {"--set-file-chooser"},
        {"--unset-file-chooser"},
        {"--set-file-manager"},
    }};
    for (const std::string_view flag : {"--activate", "--new-window"}) {
        for (const auto& other : conflicts) {
            std::vector<std::string_view> forward;
            forward.reserve(other.size() + 1);
            forward.push_back(flag);
            forward.insert(forward.end(), other.begin(), other.end());
            CAPTURE(flag);
            CHECK_FALSE(app::parse_args(forward).has_value());

            std::vector<std::string_view> reversed{other};
            reversed.push_back(flag);
            CHECK_FALSE(app::parse_args(reversed).has_value());
        }
        CHECK_FALSE(parse({flag, "--unset-file-manager"}).has_value());
        CHECK_FALSE(parse({"--unset-file-manager", flag}).has_value());
        CHECK_FALSE(parse({flag, "/tmp/a", "/tmp/b"}).has_value());
        CHECK_FALSE(parse({flag, "", ""}).has_value());
    }
    CHECK_FALSE(parse({"--current-filter", "0"}).has_value());
    CHECK_FALSE(parse({"--title", ""}).has_value());
}

TEST_CASE("cli: --software parsing and source precedence") {
    {
        const auto args = parse({});
        REQUIRE(args.has_value());
        CHECK_FALSE(args->software);
    }
    {
        const auto args = parse({"--software"});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::window);
        CHECK(args->software);
    }
    {
        const auto args = parse({"--software", "--about"});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::about);
        CHECK(args->software);
    }
    {
        const auto args = parse({"--about", "--config", "/tmp/c.toml", "--software"});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::about);
        CHECK(args->config_path == "/tmp/c.toml");
        CHECK(args->software);
    }
    {
        const auto args = parse({"--software", "--activate", "/tmp/photos"});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::window);
        CHECK(args->software);
        CHECK(args->activate);
        CHECK(args->start_dir == "/tmp/photos");
    }
    {
        const auto args = parse({"--software", "--pick", "--folders", "--", "-dash"});
        REQUIRE(args.has_value());
        CHECK(args->software);
        CHECK(args->pick.asked);
        CHECK(args->pick.pick.folders);
        CHECK(args->start_dir == "-dash");
    }

    // Precedence: --software > [render] software > LIBGL_ALWAYS_SOFTWARE in environment.
    using Source = app::SoftwareRenderSource;
    CHECK(app::resolve_software_render(false, false, false) == Source::none);
    CHECK(app::resolve_software_render(false, false, true) == Source::environment);
    CHECK(app::resolve_software_render(false, true, false) == Source::config);
    CHECK(app::resolve_software_render(false, true, true) == Source::config);
    CHECK(app::resolve_software_render(true, false, false) == Source::flag);
    CHECK(app::resolve_software_render(true, true, false) == Source::flag);
    CHECK(app::resolve_software_render(true, false, true) == Source::flag);
    CHECK(app::resolve_software_render(true, true, true) == Source::flag);

    CHECK(app::software_render_source_label(Source::flag) == "--software");
    CHECK(app::software_render_source_label(Source::config) == "[render] software");
    CHECK(app::software_render_source_label(Source::environment) == "LIBGL_ALWAYS_SOFTWARE");
    CHECK(app::software_render_source_label(Source::none).empty());

    CHECK_FALSE(app::env_enables_software_render(nullptr));
    CHECK_FALSE(app::env_enables_software_render(""));
    CHECK_FALSE(app::env_enables_software_render("0"));
    CHECK_FALSE(app::env_enables_software_render("false"));
    CHECK_FALSE(app::env_enables_software_render("FALSE"));
    CHECK_FALSE(app::env_enables_software_render("no"));
    CHECK_FALSE(app::env_enables_software_render("n"));
    CHECK(app::env_enables_software_render("1"));
    CHECK(app::env_enables_software_render("true"));
    CHECK(app::env_enables_software_render("TRUE"));
    CHECK(app::env_enables_software_render("yes"));
    CHECK(app::env_enables_software_render("Y"));
    CHECK(app::env_enables_software_render("t"));
}

TEST_CASE("cli: folder_chooser_args forwards --config and --software") {
    const auto parent = parse({"--config", "/tmp/custom.toml", "--software"});
    REQUIRE(parent.has_value());
    const std::vector<std::string> argv =
        app::folder_chooser_args(*parent, "Choose Folder", "/tmp/-start");
    CHECK(argv == std::vector<std::string>{"--pick", "--folders", "--title", "Choose Folder",
                                           "--config", "/tmp/custom.toml", "--software", "--",
                                           "/tmp/-start"});

    std::vector<std::string_view> views(argv.begin(), argv.end());
    const auto child = app::parse_args(views);
    REQUIRE(child.has_value());
    CHECK(child->pick.asked);
    CHECK(child->pick.pick.folders);
    CHECK(child->pick.title == "Choose Folder");
    CHECK(child->config_path == "/tmp/custom.toml");
    CHECK(child->software);
    CHECK(child->start_dir == "/tmp/-start");

    // Without --config or --software, neither option is added.
    const auto plain = parse({});
    REQUIRE(plain.has_value());
    CHECK(
        app::folder_chooser_args(*plain, "Choose Folder", "/tmp") ==
        std::vector<std::string>{"--pick", "--folders", "--title", "Choose Folder", "--", "/tmp"});
}

TEST_CASE("cli: --help and -h select the help command") {
    for (const std::string_view flag : {"--help", "-h"}) {
        CAPTURE(flag);
        const auto args = parse({flag});
        REQUIRE(args.has_value());
        CHECK(args->command == app::Command::help);
    }
    CHECK_FALSE(parse({"--help", "--version"}).has_value());
    CHECK_FALSE(parse({"--activate", "--help"}).has_value());
    const auto literal = parse({"--", "-h"});
    REQUIRE(literal.has_value());
    CHECK(literal->command == app::Command::window);
    CHECK(literal->start_dir == "-h");
}

TEST_CASE("cli: trash URIs, file:// URIs, invalid URIs, and mode restrictions") {
    using nordend::fs::trash_path;

    SUBCASE("all local trash URI forms resolve to fs::trash_path()") {
        for (const std::string_view uri :
             {"trash:", "trash:/", "trash://", "trash:///", "TRASH:", "Trash:/", "TRASH:///",
              "trash://localhost/", "trash://localhost/item", "trash:///file", "trash:///a/b/c",
              "trash:/file"}) {
            CAPTURE(uri);
            const auto args = parse({uri});
            REQUIRE(args.has_value());
            CHECK(args->start_dir == trash_path());
        }
        const auto activate = parse({"--activate", "trash:///"});
        REQUIRE(activate.has_value());
        CHECK(activate->activate);
        CHECK(activate->start_dir == trash_path());

        const auto after_dash = parse({"--", "trash:/"});
        REQUIRE(after_dash.has_value());
        CHECK(after_dash->start_dir == trash_path());
    }

    SUBCASE("literal folder named trash: and plain paths stay local paths") {
        for (const std::string_view path :
             {"./trash:", "/tmp/trash:", "sub/trash:", "notes:2026", "12:30"}) {
            CAPTURE(path);
            const auto args = parse({path});
            REQUIRE(args.has_value());
            CHECK(args->start_dir == path);
            CHECK_FALSE(nordend::fs::is_trash(args->start_dir));
        }
        CHECK(app::start_folder(trash_path()) == trash_path());
        CHECK(app::resolve_open_folder(trash_path()) == trash_path());
        const std::filesystem::path literal_trash = app::resolve_open_folder("./trash:");
        CHECK(literal_trash.is_absolute());
        CHECK(literal_trash.filename() == "trash:");
        CHECK_FALSE(nordend::fs::is_trash(literal_trash));
    }

    SUBCASE("file:// URIs decode spaces, non-ASCII, and localhost") {
        const auto space = parse({"file:///tmp/my%20folder/"});
        REQUIRE(space.has_value());
        CHECK(space->start_dir == "/tmp/my folder");

        const auto utf8_escaped = parse({"file:///tmp/za%C5%BC%C3%B3%C5%82%C4%87"});
        REQUIRE(utf8_escaped.has_value());
        CHECK(utf8_escaped->start_dir == "/tmp/za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87");

        const auto utf8_raw = parse({"file:///tmp/za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87"});
        REQUIRE(utf8_raw.has_value());
        CHECK(utf8_raw->start_dir == "/tmp/za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87");

        const auto localhost = parse({"FILE://LOCALHOST/var/tmp"});
        REQUIRE(localhost.has_value());
        CHECK(localhost->start_dir == "/var/tmp");

        std::array<char, 256> host_buf{};
        if (::gethostname(host_buf.data(), host_buf.size() - 1) == 0 && host_buf[0] != '\0') {
            const std::string host{host_buf.data()};
            std::string flipped = host;
            for (char& c : flipped) {
                if (c >= 'a' && c <= 'z') {
                    c = static_cast<char>(c - 'a' + 'A');
                } else if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            const auto own_host = parse({"file://" + host + "/var/tmp"});
            REQUIRE(own_host.has_value());
            CHECK(own_host->start_dir == "/var/tmp");

            const auto own_host_case = parse({"file://" + flipped + "/var/tmp"});
            REQUIRE(own_host_case.has_value());
            CHECK(own_host_case->start_dir == "/var/tmp");

            CHECK_FALSE(parse({"file://" + host + "-other/var/tmp"}).has_value());
        }

        const auto root = parse({"file:///"});
        REQUIRE(root.has_value());
        CHECK(root->start_dir == "/");

        const auto pick_uri = parse({"--pick", "file:///tmp/my%20folder"});
        REQUIRE(pick_uri.has_value());
        CHECK(pick_uri->pick.asked);
        CHECK(pick_uri->start_dir == "/tmp/my folder");
    }

    SUBCASE("invalid hosts, malformed file URIs, and other schemes fail with an error") {
        for (const std::string_view bad :
             {"file://other-host/tmp", "file://", "file:relative/path", "file:/tmp",
              "file:///tmp/bad%00name", "trash://other-host/", "trash://other-host/item",
              "http://example.com", "https://example.com/a", "smb://server/share",
              "sftp://user@host/dir", "ftp://host/file", "recent:///"}) {
            CAPTURE(bad);
            const auto args = parse({bad});
            CHECK_FALSE(args.has_value());
            if (!args) {
                CHECK_FALSE(args.error().empty());
            }
        }
    }

    SUBCASE("--pick, --reveal, and --properties reject trash URIs with a clear error") {
        for (const std::string_view uri : {"trash:", "trash:/", "trash:///", "trash:///item"}) {
            CAPTURE(uri);
            CHECK_FALSE(parse({"--pick", uri}).has_value());
            CHECK_FALSE(parse({uri, "--pick"}).has_value());
            CHECK_FALSE(parse({"--reveal", uri}).has_value());
            CHECK_FALSE(parse({"--reveal", "/tmp/a", uri}).has_value());
            CHECK_FALSE(parse({"--properties", uri}).has_value());
        }
        CHECK_FALSE(parse({"--pick", "file://other-host/tmp"}).has_value());
        CHECK_FALSE(parse({"--pick", "http://example.com"}).has_value());

        CHECK(parse({"--pick", "./trash:"}).has_value());
        CHECK(parse({"--reveal", "./trash:"}).has_value());
        CHECK(parse({"--properties", "./trash:"}).has_value());
    }
}

TEST_CASE("application: Open URI and platform_data validation") {
    SUBCASE("valid local file URIs") {
        const auto plain = platform::parse_open_uri("file:///tmp/photos");
        REQUIRE(plain.has_value());
        CHECK(*plain == "/tmp/photos");

        const auto encoded = platform::parse_open_uri("file:///tmp/my%20folder/");
        REQUIRE(encoded.has_value());
        CHECK(*encoded == "/tmp/my folder");

        const auto localhost = platform::parse_open_uri("file://localhost/var/tmp");
        REQUIRE(localhost.has_value());
        CHECK(*localhost == "/var/tmp");

        const auto root = platform::parse_open_uri("file:///");
        REQUIRE(root.has_value());
        CHECK(*root == "/");

        for (const std::string_view trash_uri : {"trash:", "trash:/", "trash:///", "trash:///item",
                                                 "TRASH:///", "trash://localhost/item"}) {
            CAPTURE(trash_uri);
            const auto trash = platform::parse_open_uri(trash_uri);
            REQUIRE(trash.has_value());
            CHECK(*trash == nordend::fs::trash_path());
        }
    }

    SUBCASE("rejected URIs") {
        CHECK_FALSE(platform::parse_open_uri("").has_value());
        CHECK_FALSE(platform::parse_open_uri("/tmp/not-a-uri").has_value());
        CHECK_FALSE(platform::parse_open_uri("https://example.com/tmp").has_value());
        CHECK_FALSE(platform::parse_open_uri("smb://server/share").has_value());
        CHECK_FALSE(platform::parse_open_uri("trash://other-host/").has_value());
        CHECK_FALSE(platform::parse_open_uri("trash://other-host/item").has_value());
        CHECK_FALSE(platform::parse_open_uri(std::string_view{"trash:///a\0b", 12}).has_value());
        CHECK_FALSE(platform::parse_open_uri("file:relative/path").has_value());
        CHECK_FALSE(platform::parse_open_uri("file://").has_value());
        CHECK_FALSE(platform::parse_open_uri("file://other-host/tmp").has_value());
        CHECK_FALSE(platform::parse_open_uri("file:///tmp/bad%00name").has_value());

        const std::string too_long =
            "file:///" + std::string(platform::kMaxApplicationUriBytes, 'a');
        CHECK_FALSE(platform::parse_open_uri(too_long).has_value());
        const std::string too_long_trash =
            "trash:///" + std::string(platform::kMaxApplicationUriBytes, 'a');
        CHECK_FALSE(platform::parse_open_uri(too_long_trash).has_value());
    }

    SUBCASE("Open URI count cap") {
        dbus::Writer ok_body;
        REQUIRE(ok_body.open_array("s").has_value());
        for (std::size_t i = 0; i < platform::kMaxOpenUris; ++i) {
            REQUIRE(ok_body.string("file:///tmp/dir" + std::to_string(i)).has_value());
        }
        REQUIRE(ok_body.close().has_value());
        write_empty_platform_data(ok_body);
        const auto ok_msg = make_message("Open", ok_body);
        const auto ok_parsed = platform::parse_open_call(ok_msg.view);
        REQUIRE(ok_parsed.has_value());
        CHECK(ok_parsed->paths.size() == platform::kMaxOpenUris);

        dbus::Writer over_body;
        REQUIRE(over_body.open_array("s").has_value());
        for (std::size_t i = 0; i <= platform::kMaxOpenUris; ++i) {
            REQUIRE(over_body.string("file:///tmp/dir" + std::to_string(i)).has_value());
        }
        REQUIRE(over_body.close().has_value());
        write_empty_platform_data(over_body);
        const auto over_msg = make_message("Open", over_body);
        CHECK_FALSE(platform::parse_open_call(over_msg.view).has_value());
    }

    SUBCASE("platform_data token, fallback, unknown keys, and limits") {
        dbus::Writer act_body;
        REQUIRE(act_body.open_array("{sv}").has_value());
        REQUIRE(act_body.open_dict_entry().has_value());
        REQUIRE(act_body.string("unknown-key").has_value());
        REQUIRE(act_body.open_variant("u").has_value());
        REQUIRE(act_body.uint32(42).has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.open_dict_entry().has_value());
        REQUIRE(act_body.string("desktop-startup-id").has_value());
        REQUIRE(act_body.open_variant("s").has_value());
        REQUIRE(act_body.string("legacy-id").has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.open_dict_entry().has_value());
        REQUIRE(act_body.string("activation-token").has_value());
        REQUIRE(act_body.open_variant("s").has_value());
        REQUIRE(act_body.string("xdg-token-123").has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.close().has_value());
        REQUIRE(act_body.close().has_value());
        const auto act_msg = make_message("Activate", act_body);
        const auto parsed = platform::parse_activate_call(act_msg.view);
        REQUIRE(parsed.has_value());
        CHECK(parsed->activation_token == "xdg-token-123");

        // Fallback to desktop-startup-id when activation-token is absent.
        dbus::Writer fallback_body;
        write_token_platform_data(fallback_body, "desktop-startup-id", "startup-42");
        const auto fallback_msg = make_message("Activate", fallback_body);
        const auto fallback_parsed = platform::parse_activate_call(fallback_msg.view);
        REQUIRE(fallback_parsed.has_value());
        CHECK(fallback_parsed->activation_token == "startup-42");

        // Empty platform_data yields an empty token for both Activate and Open.
        {
            dbus::Writer empty_act;
            write_empty_platform_data(empty_act);
            const auto parsed_empty =
                platform::parse_activate_call(make_message("Activate", empty_act).view);
            REQUIRE(parsed_empty.has_value());
            CHECK(parsed_empty->activation_token.empty());

            dbus::Writer empty_open;
            REQUIRE(empty_open.open_array("s").has_value());
            REQUIRE(empty_open.string("file:///tmp").has_value());
            REQUIRE(empty_open.close().has_value());
            write_empty_platform_data(empty_open);
            const auto parsed_open =
                platform::parse_open_call(make_message("Open", empty_open).view);
            REQUIRE(parsed_open.has_value());
            CHECK(parsed_open->activation_token.empty());
            REQUIRE(parsed_open->paths.size() == 1);
            CHECK(parsed_open->paths[0] == "/tmp");
        }

        // Reject control characters (LF, CR, TAB, ESC) and oversize tokens.
        for (const std::string_view bad_tok :
             {"tok\ninjected", "tok\rinjected", "tok\tbad", "tok\x1b[31m"}) {
            dbus::Writer bad_ctrl;
            write_token_platform_data(bad_ctrl, "activation-token", bad_tok);
            CAPTURE(bad_tok);
            CHECK_FALSE(platform::parse_activate_call(make_message("Activate", bad_ctrl).view));
        }

        dbus::Writer bad_len;
        write_token_platform_data(bad_len, "activation-token",
                                  std::string(platform::kMaxActivationTokenBytes + 1, 'x'));
        CHECK_FALSE(platform::parse_activate_call(make_message("Activate", bad_len).view));

        // platform_data entry count cap (kMaxPlatformDataEntries accepted, +1 rejected).
        const auto build_entries = [](std::size_t count) {
            dbus::Writer body;
            REQUIRE(body.open_array("{sv}").has_value());
            for (std::size_t i = 0; i < count; ++i) {
                REQUIRE(body.open_dict_entry().has_value());
                REQUIRE(body.string("k" + std::to_string(i)).has_value());
                REQUIRE(body.open_variant("u").has_value());
                REQUIRE(body.uint32(static_cast<std::uint32_t>(i)).has_value());
                REQUIRE(body.close().has_value());
                REQUIRE(body.close().has_value());
            }
            REQUIRE(body.close().has_value());
            return body;
        };
        CHECK(platform::parse_activate_call(
                  make_message("Activate", build_entries(platform::kMaxPlatformDataEntries)).view)
                  .has_value());
        CHECK_FALSE(
            platform::parse_activate_call(
                make_message("Activate", build_entries(platform::kMaxPlatformDataEntries + 1)).view)
                .has_value());
    }
}

TEST_CASE("browser: open_or_select_tabs switches to open tab, opens new one, skips missing") {
    const TempDir dir;
    const std::filesystem::path a = dir.path / "a";
    const std::filesystem::path b = dir.path / "b";
    const std::filesystem::path c = dir.path / "c";
    const std::filesystem::path file = dir.path / "plain.txt";
    std::filesystem::create_directories(a);
    std::filesystem::create_directories(b);
    std::filesystem::create_directories(c);
    std::ofstream{file} << "hello";

    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(a);
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));

    // New folder opens in a new tab and activates it.
    browser.open_or_select_tabs({b});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 2);
    CHECK(browser.active_tab() == 1);
    CHECK(browser.columns().focused_folder()->path() == b);

    // Folder already open in tab 0 switches back without adding a third tab.
    browser.open_or_select_tabs({a});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 2);
    CHECK(browser.active_tab() == 0);
    CHECK(browser.columns().focused_folder()->path() == a);

    // Non-existent path and regular file are ignored without changing tabs.
    browser.open_or_select_tabs({dir.path / "missing", file});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 2);
    CHECK(browser.active_tab() == 0);

    // Split view: requesting a folder shown in the inactive secondary pane focuses that pane.
    browser.toggle_split();
    browser.open(c);
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    browser.select_tab(1);
    REQUIRE(browser.active_tab() == 1);
    browser.open_or_select_tabs({c});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 2);
    CHECK(browser.active_tab() == 0);
    CHECK(browser.secondary_active());
    CHECK(browser.columns().focused_folder()->path() == c);

    // Symlink tab: opening a tab via its symlink path and requesting the same symlink switches to
    // that tab instead of duplicating it.
    const std::filesystem::path d = dir.path / "d";
    std::filesystem::create_directories(d);
    const std::filesystem::path link_d = dir.path / "link_d";
    std::filesystem::create_directory_symlink(d, link_d);
    browser.open_tab(link_d, true);
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    const std::size_t link_tab = browser.active_tab();
    REQUIRE(browser.tab_count() == 3);
    browser.select_tab(0);
    REQUIRE(browser.active_tab() == 0);
    browser.open_or_select_tabs({link_d});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 3);
    CHECK(browser.active_tab() == link_tab);

    // Trash URI opens the trash view in a new tab (isolated to TempDir) and reuses it on repeat.
    struct TrashGuard {
        nordend::fs::TrashSources before{nordend::fs::trash_sources()};

        explicit TrashGuard(const std::filesystem::path& home) {
            nordend::fs::set_trash_sources(
                {.home = home, .tops = std::vector<std::filesystem::path>{}, .uid = geteuid()});
        }

        ~TrashGuard() { nordend::fs::set_trash_sources(before); }

        TrashGuard(const TrashGuard&) = delete;
        TrashGuard& operator=(const TrashGuard&) = delete;
        TrashGuard(TrashGuard&&) = delete;
        TrashGuard& operator=(TrashGuard&&) = delete;
    };

    const TrashGuard trash_guard{dir.path / "Trash"};
    browser.open_or_select_tabs({nordend::fs::trash_path()});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    const std::size_t trash_tab = browser.active_tab();
    CHECK(browser.tab_count() == 4);
    REQUIRE(browser.columns().focused_folder() != nullptr);
    CHECK(browser.columns().focused_folder()->is_trash());
    CHECK(browser.columns().focused_folder()->path() == nordend::fs::trash_path());

    browser.select_tab(0);
    REQUIRE(browser.active_tab() == 0);
    browser.open_or_select_tabs({nordend::fs::trash_path()});
    REQUIRE(run_loop_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.tab_count() == 4);
    CHECK(browser.active_tab() == trash_tab);
    CHECK(browser.columns().focused_folder()->is_trash());
}

TEST_CASE(
    "application service: Activate, Open, queue handoff, timeouts, bad URIs, and no fd leak") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        const PrivateBus bus{socket};
        if (!bus.running()) {
            MESSAGE("dbus-daemon not installed; skipping private-bus application tests");
            return;
        }
        const auto address = dbus::parse_address("unix:path=" + socket.string());
        REQUIRE(address.has_value());

        SUBCASE("client returns not_running quickly when the bus socket does not exist") {
            const auto missing =
                dbus::parse_address("unix:path=" + (dir.path / "missing-bus").string());
            REQUIRE(missing.has_value());
            const auto start = std::chrono::steady_clock::now();
            const platform::ActivateResult result =
                platform::activate_existing(*missing, {}, "tok-missing", 1000ms);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(result.status == platform::ActivateStatus::not_running);
            CHECK(elapsed < 500ms);
        }

        SUBCASE("client returns not_running quickly when no instance owns the name") {
            const auto start = std::chrono::steady_clock::now();
            const platform::ActivateResult result =
                platform::activate_existing(*address, {}, "tok-nobody", 1000ms);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(result.status == platform::ActivateStatus::not_running);
            CHECK(elapsed < 500ms);
        }

        SUBCASE(
            "server receives Activate and Open with token, rejects bad URIs and ActivateAction") {
            EventLoop loop;
            int activate_count = 0;
            std::string last_activate_token;
            int open_count = 0;
            std::vector<std::filesystem::path> last_open_paths;
            std::string last_open_token;

            platform::ApplicationService service{
                loop,
                platform::ApplicationHandlers{
                    .on_activate =
                        [&](const std::string& token) {
                            ++activate_count;
                            last_activate_token = token;
                        },
                    .on_open =
                        [&](const std::vector<std::filesystem::path>& paths,
                            const std::string& token) {
                            ++open_count;
                            last_open_paths = paths;
                            last_open_token = token;
                        },
                    .on_name_changed = {},
                },
                *address};
            REQUIRE(run_loop_until(loop, [&] { return service.owns_name(); }));

            // Activate with token.
            {
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, {}, "tok-activate-1", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(activate_count == 1);
                CHECK(last_activate_token == "tok-activate-1");
            }

            // Activate without a token (empty platform_data).
            {
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, {}, "", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(activate_count == 2);
                CHECK(last_activate_token.empty());
            }

            // Open with folder and token.
            {
                const std::array<std::filesystem::path, 1> paths{"/tmp/nordend test dir"};
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, paths, "tok-open-2", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(open_count == 1);
                REQUIRE(last_open_paths.size() == 1);
                CHECK(last_open_paths[0] == "/tmp/nordend test dir");
                CHECK(last_open_token == "tok-open-2");
            }

            // Open with trash path via activate_existing.
            {
                const std::array<std::filesystem::path, 1> paths{nordend::fs::trash_path()};
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, paths, "tok-trash-3", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(open_count == 2);
                REQUIRE(last_open_paths.size() == 1);
                CHECK(last_open_paths[0] == nordend::fs::trash_path());
                CHECK(last_open_token == "tok-trash-3");
            }

            // Direct D-Bus Open from another program with all trash URI forms.
            {
                bool trash_open_ok = false;
                std::string bad_trash_error;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    auto conn = dbus::Connection::connect(*address);
                    if (!conn) {
                        done.store(true, std::memory_order_release);
                        return;
                    }
                    const auto deadline = dbus::Connection::Clock::now() + 2000ms;

                    dbus::Writer trash_open;
                    const bool trash_built = trash_open.open_array("s").has_value() &&
                                             trash_open.string("trash:").has_value() &&
                                             trash_open.string("trash:/").has_value() &&
                                             trash_open.string("trash:///").has_value() &&
                                             trash_open.string("trash:///item").has_value() &&
                                             trash_open.close().has_value() &&
                                             trash_open.open_array("{sv}").has_value() &&
                                             trash_open.close().has_value();
                    if (trash_built) {
                        bool call_done = false;
                        const dbus::CallParams open_params{
                            .destination = platform::kApplicationBusName,
                            .path = platform::kApplicationPath,
                            .interface = platform::kApplicationInterface,
                            .member = "Open",
                            .flags = dbus::kNoAutoStart,
                        };
                        if ((*conn)->call(
                                open_params, trash_open,
                                [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                    call_done = true;
                                    trash_open_ok = reply.has_value();
                                })) {
                            static_cast<void>(
                                dbus::run_until(**conn, [&] { return call_done; }, deadline));
                        }
                    }

                    dbus::Writer bad_trash;
                    const bool bad_trash_built =
                        bad_trash.open_array("s").has_value() &&
                        bad_trash.string("trash://other-host/item").has_value() &&
                        bad_trash.close().has_value() && bad_trash.open_array("{sv}").has_value() &&
                        bad_trash.close().has_value();
                    if (bad_trash_built) {
                        bool bad_done = false;
                        const dbus::CallParams open_params{
                            .destination = platform::kApplicationBusName,
                            .path = platform::kApplicationPath,
                            .interface = platform::kApplicationInterface,
                            .member = "Open",
                            .flags = dbus::kNoAutoStart,
                        };
                        if ((*conn)->call(
                                open_params, bad_trash,
                                [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                    bad_done = true;
                                    if (!reply &&
                                        reply.error().kind == dbus::CallErrorKind::remote) {
                                        bad_trash_error = reply.error().name;
                                    }
                                })) {
                            static_cast<void>(
                                dbus::run_until(**conn, [&] { return bad_done; }, deadline));
                        }
                    }

                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(trash_open_ok);
                CHECK(bad_trash_error == "org.freedesktop.DBus.Error.InvalidArgs");
                CHECK(open_count == 3);
                CHECK(last_open_paths == std::vector<std::filesystem::path>{
                                             nordend::fs::trash_path(), nordend::fs::trash_path(),
                                             nordend::fs::trash_path(), nordend::fs::trash_path()});
            }

            // Bad URIs rejected with InvalidArgs; ActivateAction rejected with NotSupported.
            {
                std::string bad_uri_error;
                std::string action_error;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    auto conn = dbus::Connection::connect(*address);
                    if (!conn) {
                        done.store(true, std::memory_order_release);
                        return;
                    }
                    const auto deadline = dbus::Connection::Clock::now() + 2000ms;

                    dbus::Writer bad_open;
                    const bool bad_built =
                        bad_open.open_array("s").has_value() &&
                        bad_open.string("https://example.com/nope").has_value() &&
                        bad_open.close().has_value() && bad_open.open_array("{sv}").has_value() &&
                        bad_open.close().has_value();
                    if (!bad_built) {
                        done.store(true, std::memory_order_release);
                        return;
                    }

                    bool bad_done = false;
                    const dbus::CallParams open_params{
                        .destination = platform::kApplicationBusName,
                        .path = platform::kApplicationPath,
                        .interface = platform::kApplicationInterface,
                        .member = "Open",
                        .flags = dbus::kNoAutoStart,
                    };
                    if ((*conn)->call(
                            open_params, bad_open,
                            [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                bad_done = true;
                                if (!reply && reply.error().kind == dbus::CallErrorKind::remote) {
                                    bad_uri_error = reply.error().name;
                                }
                            })) {
                        static_cast<void>(
                            dbus::run_until(**conn, [&] { return bad_done; }, deadline));
                    }

                    dbus::Writer action_body;
                    const bool action_built = action_body.string("new-window").has_value() &&
                                              action_body.open_array("v").has_value() &&
                                              action_body.close().has_value() &&
                                              action_body.open_array("{sv}").has_value() &&
                                              action_body.close().has_value();
                    if (!action_built) {
                        done.store(true, std::memory_order_release);
                        return;
                    }

                    bool action_done = false;
                    const dbus::CallParams action_params{
                        .destination = platform::kApplicationBusName,
                        .path = platform::kApplicationPath,
                        .interface = platform::kApplicationInterface,
                        .member = "ActivateAction",
                        .flags = dbus::kNoAutoStart,
                    };
                    if ((*conn)->call(
                            action_params, action_body,
                            [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                action_done = true;
                                if (!reply && reply.error().kind == dbus::CallErrorKind::remote) {
                                    action_error = reply.error().name;
                                }
                            })) {
                        static_cast<void>(
                            dbus::run_until(**conn, [&] { return action_done; }, deadline));
                    }

                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(bad_uri_error == "org.freedesktop.DBus.Error.InvalidArgs");
                CHECK(action_error == "org.freedesktop.DBus.Error.NotSupported");
                CHECK(open_count == 3);  // rejected Open never reached handler
            }
        }

        SUBCASE("second server queues and acquires the name when the first closes") {
            EventLoop loop;
            int first_hits = 0;
            int second_hits = 0;
            std::string second_token;

            auto first = std::make_unique<platform::ApplicationService>(
                loop,
                platform::ApplicationHandlers{
                    .on_activate = [&](const std::string& /*token*/) { ++first_hits; },
                    .on_open = {},
                    .on_name_changed = {},
                },
                *address);
            REQUIRE(run_loop_until(loop, [&] { return first->owns_name(); }));

            bool second_acquired = false;
            auto second = std::make_unique<platform::ApplicationService>(
                loop,
                platform::ApplicationHandlers{
                    .on_activate =
                        [&](const std::string& token) {
                            ++second_hits;
                            second_token = token;
                        },
                    .on_open = {},
                    .on_name_changed =
                        [&](bool owned) {
                            if (owned) {
                                second_acquired = true;
                            }
                        },
                },
                *address);

            // Wait until second is confirmed in the RequestName queue, then verify first still
            // handles calls.
            REQUIRE(run_loop_until(loop, [&] { return second->queued(); }));
            CHECK_FALSE(second->owns_name());
            {
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, {}, "tok-first", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(first_hits == 1);
                CHECK(second_hits == 0);
                CHECK_FALSE(second->owns_name());
            }

            // Close first: second automatically receives NameAcquired and takes over.
            first.reset();
            REQUIRE(run_loop_until(loop, [&] { return second_acquired && second->owns_name(); }));
            CHECK_FALSE(second->queued());

            {
                platform::ActivateResult res;
                std::atomic<bool> done{false};
                std::thread client([&] {
                    res = platform::activate_existing(*address, {}, "tok-second", 2000ms);
                    done.store(true, std::memory_order_release);
                });
                REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
                client.join();
                CHECK(res.status == platform::ActivateStatus::activated);
                CHECK(second_hits == 1);
                CHECK(second_token == "tok-second");
            }
        }

        SUBCASE("destroying ApplicationService inside on_name_changed and on_activate is safe") {
            EventLoop loop;
            bool destroyed_on_name = false;
            std::unique_ptr<platform::ApplicationService> first;
            first = std::make_unique<platform::ApplicationService>(
                loop,
                platform::ApplicationHandlers{
                    .on_activate = {},
                    .on_open = {},
                    .on_name_changed =
                        [&](bool owned) {
                            if (owned) {
                                destroyed_on_name = true;
                                first.reset();
                            }
                        },
                },
                *address);
            REQUIRE(run_loop_until(loop, [&] { return destroyed_on_name && first == nullptr; }));

            bool destroyed_on_activate = false;
            std::unique_ptr<platform::ApplicationService> second;
            second = std::make_unique<platform::ApplicationService>(
                loop,
                platform::ApplicationHandlers{
                    .on_activate =
                        [&](const std::string& /*token*/) {
                            destroyed_on_activate = true;
                            second.reset();
                        },
                    .on_open = {},
                    .on_name_changed = {},
                },
                *address);
            REQUIRE(run_loop_until(loop, [&] { return second && second->owns_name(); }));

            std::atomic<bool> done{false};
            std::thread client([&] {
                static_cast<void>(platform::activate_existing(*address, {}, "tok-bye", 2000ms));
                done.store(true, std::memory_order_release);
            });
            REQUIRE(run_loop_until(loop, [&] { return done.load(std::memory_order_acquire); }));
            client.join();
            CHECK(destroyed_on_activate);
            CHECK(second == nullptr);
        }

        SUBCASE("killing the bus drops ownership, clears queued, and notifies on_name_changed") {
            const std::filesystem::path drop_socket = dir.path / "drop-bus";
            PrivateBus drop_bus{drop_socket};
            REQUIRE(drop_bus.running());
            const auto drop_addr = dbus::parse_address("unix:path=" + drop_socket.string());
            REQUIRE(drop_addr.has_value());

            EventLoop loop;
            int first_lost_events = 0;
            platform::ApplicationService first{loop,
                                               platform::ApplicationHandlers{
                                                   .on_activate = {},
                                                   .on_open = {},
                                                   .on_name_changed =
                                                       [&](bool owned) {
                                                           if (!owned) {
                                                               ++first_lost_events;
                                                           }
                                                       },
                                               },
                                               *drop_addr};
            REQUIRE(run_loop_until(loop, [&] { return first.owns_name(); }));

            platform::ApplicationService second{loop, platform::ApplicationHandlers{}, *drop_addr};
            REQUIRE(run_loop_until(loop, [&] { return second.queued(); }));
            CHECK_FALSE(second.owns_name());

            drop_bus.kill();
            REQUIRE(
                run_loop_until(loop, [&] { return !first.available() && !second.available(); }));
            CHECK_FALSE(first.owns_name());
            CHECK_FALSE(first.queued());
            CHECK(first_lost_events == 1);
            CHECK_FALSE(second.owns_name());
            CHECK_FALSE(second.queued());
        }

        SUBCASE("client times out cleanly against a hanging server") {
            auto hanging = dbus::Connection::connect(*address);
            REQUIRE(hanging.has_value());
            const auto acquired = dbus::request_name(**hanging, platform::kApplicationBusName,
                                                     dbus::kRequestNameDoNotQueue,
                                                     dbus::Connection::Clock::now() + 2000ms);
            REQUIRE(acquired.has_value());
            REQUIRE(dbus::is_name_acquired(*acquired));

            const auto start = std::chrono::steady_clock::now();
            const platform::ActivateResult res =
                platform::activate_existing(*address, {}, "tok-hang", 150ms);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(res.status == platform::ActivateStatus::failed);
            CHECK(elapsed >= 100ms);
            CHECK(elapsed < 1500ms);
        }
    }

    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}
