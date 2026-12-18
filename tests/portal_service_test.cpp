// The file chooser service (ROADMAP 4a): OpenFile's options, untrusted caller limits, the
// picker's command line and output, and the whole round on a private bus with a made-up picker in
// place of nordend --pick.
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/portal/file_chooser.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

namespace dbus = nordend::platform::dbus;
namespace portal = nordend::portal;
using nordend::core::EventLoop;
using nordend::platform::DbusLoop;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kHandle = "/org/freedesktop/portal/desktop/request/1_42/t1";

int exited(int code) {
    return static_cast<int>(static_cast<unsigned>(code) << 8U);
}  // as waitpid() puts an exit status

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

std::vector<std::byte> nul_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size() + 1);
    for (const char ch : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    out.push_back(std::byte{0});
    return out;
}

void write_opt_bool(dbus::Writer& w, std::string_view key, bool val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("b").has_value());
    REQUIRE(w.boolean(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_u32(dbus::Writer& w, std::string_view key, std::uint32_t val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("u").has_value());
    REQUIRE(w.uint32(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_string(dbus::Writer& w, std::string_view key, std::string_view val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("s").has_value());
    REQUIRE(w.string(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_path_bytes(dbus::Writer& w, std::string_view key, std::string_view text) {
    const std::vector<std::byte> raw = nul_bytes(text);
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("ay").has_value());
    REQUIRE(w.bytes(raw).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_filter_struct(dbus::Writer& w, const portal::Filter& filter) {
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.string(filter.label).has_value());
    REQUIRE(w.open_array("(us)").has_value());
    for (const portal::FilterRule& rule : filter.rules) {
        REQUIRE(w.open_struct().has_value());
        REQUIRE(w.uint32(rule.type).has_value());
        REQUIRE(w.string(rule.pattern).has_value());
        REQUIRE(w.close().has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_filters(dbus::Writer& w, const std::vector<portal::Filter>& filters) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("filters").has_value());
    REQUIRE(w.open_variant("a(sa(us))").has_value());
    REQUIRE(w.open_array("(sa(us))").has_value());
    for (const portal::Filter& filter : filters) {
        write_filter_struct(w, filter);
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_current_filter(dbus::Writer& w, const portal::Filter& filter) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("current_filter").has_value());
    REQUIRE(w.open_variant("(sa(us))").has_value());
    write_filter_struct(w, filter);
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_choices(dbus::Writer& w, const std::vector<portal::Choice>& choices) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("choices").has_value());
    REQUIRE(w.open_variant("a(ssa(ss)s)").has_value());
    REQUIRE(w.open_array("(ssa(ss)s)").has_value());
    for (const portal::Choice& choice : choices) {
        REQUIRE(w.open_struct().has_value());
        REQUIRE(w.string(choice.id).has_value());
        REQUIRE(w.string(choice.label).has_value());
        REQUIRE(w.open_array("(ss)").has_value());
        for (const portal::ChoiceOption& option : choice.options) {
            REQUIRE(w.open_struct().has_value());
            REQUIRE(w.string(option.id).has_value());
            REQUIRE(w.string(option.label).has_value());
            REQUIRE(w.close().has_value());
        }
        REQUIRE(w.close().has_value());
        REQUIRE(w.string(choice.selected).has_value());
        REQUIRE(w.close().has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_opt_files(dbus::Writer& w, const std::vector<std::string>& files) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string("files").has_value());
    REQUIRE(w.open_variant("aay").has_value());
    REQUIRE(w.open_array("ay").has_value());
    for (const std::string& file : files) {
        const std::vector<std::byte> raw = nul_bytes(file);
        REQUIRE(w.bytes(raw).has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

using OptionsWriter = std::function<void(dbus::Writer&)>;

dbus::Writer build_chooser_body(std::string_view handle, std::string_view app_id,
                                std::string_view parent_window, std::string_view title,
                                const OptionsWriter& write_options = {}) {
    dbus::Writer w;
    REQUIRE(w.object_path(handle).has_value());
    REQUIRE(w.string(app_id).has_value());
    REQUIRE(w.string(parent_window).has_value());
    REQUIRE(w.string(title).has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    if (write_options) {
        write_options(w);
    }
    REQUIRE(w.close().has_value());
    return w;
}

std::expected<portal::ParsedChooserCall, dbus::Error> parse_call(
    portal::ChooserMethod method, std::string_view handle, std::string_view title,
    std::string_view parent_window, const OptionsWriter& write_options = {}) {
    const dbus::Writer body =
        build_chooser_body(handle, "org.example.App", parent_window, title, write_options);
    dbus::Header hdr{};
    hdr.type = dbus::MessageType::method_call;
    hdr.serial = 1;
    hdr.path = portal::kObjectPath;
    hdr.interface = portal::kFileChooser;
    hdr.member = "OpenFile";
    auto built = dbus::build_message(hdr, body);
    REQUIRE(built.has_value());
    auto parsed = dbus::parse_message(built->bytes);
    REQUIRE(parsed.has_value());
    return portal::parse_chooser_call(method, *parsed);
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

struct DecodedReply {
    bool arrived{false};
    bool has_error{false};
    std::string error_name;
    std::uint32_t response{99};
    std::vector<std::string> uris;
    bool has_current_filter{false};
    portal::Filter current_filter;
    std::vector<portal::ChoiceOption> choices;
};

void decode_chooser_reply(const dbus::ReceivedMessage& msg, DecodedReply& out) {
    REQUIRE(msg.header().signature == "ua{sv}");
    dbus::Reader reader = msg.reader();
    const auto response = reader.uint32();
    REQUIRE(response.has_value());
    out.response = *response;

    const auto ok = dbus::read_properties(
        reader,
        [&](std::string_view key, dbus::VariantReader& val) -> std::expected<void, dbus::Error> {
            if (key == "uris") {
                const auto read =
                    val.read_as("as", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto e = r.enter_array(); !e) {
                            return e;
                        }
                        while (!r.at_end()) {
                            const auto uri = r.string();
                            if (!uri) {
                                return std::unexpected(uri.error());
                            }
                            out.uris.emplace_back(*uri);
                        }
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
            } else if (key == "current_filter") {
                const auto read = val.read_as(
                    "(sa(us))", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto e = r.enter_struct(); !e) {
                            return e;
                        }
                        const auto label = r.string();
                        if (!label) {
                            return std::unexpected(label.error());
                        }
                        out.current_filter.label.assign(*label);
                        if (const auto e = r.enter_array(); !e) {
                            return e;
                        }
                        while (!r.at_end()) {
                            if (const auto e = r.enter_struct(); !e) {
                                return e;
                            }
                            const auto kind = r.uint32();
                            const auto pattern = r.string();
                            if (!kind || !pattern) {
                                return std::unexpected(dbus::Error{"bad filter rule"});
                            }
                            if (const auto e = r.leave(); !e) {
                                return e;
                            }
                            out.current_filter.rules.push_back(portal::FilterRule{
                                .type = *kind, .pattern = std::string{*pattern}});
                        }
                        if (const auto e = r.leave(); !e) {
                            return e;
                        }
                        out.has_current_filter = true;
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
            } else if (key == "choices") {
                const auto read =
                    val.read_as("a(ss)", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto e = r.enter_array(); !e) {
                            return e;
                        }
                        while (!r.at_end()) {
                            if (const auto e = r.enter_struct(); !e) {
                                return e;
                            }
                            const auto id = r.string();
                            const auto value = r.string();
                            if (!id || !value) {
                                return std::unexpected(dbus::Error{"bad choice"});
                            }
                            if (const auto e = r.leave(); !e) {
                                return e;
                            }
                            out.choices.push_back(portal::ChoiceOption{
                                .id = std::string{*id}, .label = std::string{*value}});
                        }
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
            }
            return {};
        });
    REQUIRE(ok.has_value());
    REQUIRE(reader.finish().has_value());
}

// A service on a private bus and a client calling it, both on one loop.
struct Round {
    TempDir dir;
    std::filesystem::path socket{dir.path / "bus"};
    PrivateBus daemon{socket};
    EventLoop loop;
    std::unique_ptr<dbus::Connection> service;
    std::unique_ptr<DbusLoop> service_bus;
    std::unique_ptr<dbus::ObjectServer> server;
    std::unique_ptr<portal::FileChooser> chooser;
    std::unique_ptr<dbus::Connection> client;
    std::unique_ptr<DbusLoop> client_bus;

    Round() = default;
    Round(const Round&) = delete;
    Round& operator=(const Round&) = delete;
    Round(Round&&) = delete;
    Round& operator=(Round&&) = delete;

    ~Round() {
        if (service) {
            service->set_lost_handler({});
            service->close();
        }
        if (client) {
            client->set_lost_handler({});
            client->close();
        }
    }

    // The made-up picker: a shell script with body, its arguments written to "args".
    void start(const std::string& body) {
        const std::filesystem::path program = dir.path / "picker";
        {
            std::ofstream out{program};
            out << "#!/bin/sh\nprintf '%s\\n' \"$@\" > '" << (dir.path / "args").string() << "'\n"
                << body << "\n";
        }
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);
        start_with(program);
    }

    // A picker script without writing to the shared "args" file (for parallel request tests).
    void start_quiet(const std::string& body) {
        const std::filesystem::path program = dir.path / "picker";
        {
            std::ofstream out{program};
            out << "#!/bin/sh\n" << body << "\n";
        }
        std::filesystem::permissions(program, std::filesystem::perms::owner_all);
        start_with(program);
    }

    void start_with(const std::filesystem::path& program) {
        const dbus::Address address{
            .kind = dbus::AddressKind::unix_path,
            .target = socket.string(),
            .guid = {},
        };
        auto svc = dbus::Connection::connect(address);
        REQUIRE(svc.has_value());
        service = std::move(*svc);
        service_bus = std::make_unique<DbusLoop>(loop, *service, "service");
        server = std::make_unique<dbus::ObjectServer>(*service, [this] { service_bus->sync(); });
        chooser = std::make_unique<portal::FileChooser>(loop, *server, program);

        const auto acquired =
            dbus::request_name(*service, portal::kBusName, dbus::kRequestNameDoNotQueue,
                               dbus::Connection::Clock::now() + 5s);
        REQUIRE(acquired.has_value());
        REQUIRE(dbus::is_name_acquired(*acquired));
        service_bus->sync();

        auto cli = dbus::Connection::connect(address);
        REQUIRE(cli.has_value());
        client = std::move(*cli);
        client_bus = std::make_unique<DbusLoop>(loop, *client, "client");
    }

    [[nodiscard]] std::shared_ptr<DecodedReply> call(
        std::string_view method, std::string_view handle,
        const OptionsWriter& write_options = {}) const {
        auto answer = std::make_shared<DecodedReply>();
        const dbus::Writer body =
            build_chooser_body(handle, "org.example.App", "", "Open a Photo", write_options);
        const dbus::CallParams params{
            .destination = portal::kBusName,
            .path = portal::kObjectPath,
            .interface = portal::kFileChooser,
            .member = method,
        };
        REQUIRE(client
                    ->call(params, body,
                           [answer](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               answer->arrived = true;
                               if (!reply) {
                                   answer->has_error = true;
                                   answer->error_name = reply.error().name;
                                   return;
                               }
                               decode_chooser_reply(*reply, *answer);
                           })
                    .has_value());
        client_bus->sync();
        return answer;
    }

    void close(std::string_view handle) const {
        const dbus::CallParams params{
            .destination = portal::kBusName,
            .path = handle,
            .interface = portal::kRequest,
            .member = "Close",
        };
        REQUIRE(client
                    ->call(params,
                           [](std::expected<dbus::ReceivedMessage, dbus::CallError> /*reply*/) {})
                    .has_value());
        client_bus->sync();
    }

    [[nodiscard]] std::shared_ptr<std::optional<std::string>> introspect(
        std::string_view path) const {
        auto xml = std::make_shared<std::optional<std::string>>();
        const dbus::CallParams params{
            .destination = portal::kBusName,
            .path = path,
            .interface = "org.freedesktop.DBus.Introspectable",
            .member = "Introspect",
        };
        REQUIRE(client
                    ->call(params,
                           [xml](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               if (!reply || reply->header().signature != "s") {
                                   *xml = std::string{};
                                   return;
                               }
                               dbus::Reader r = reply->reader();
                               const auto text = r.string();
                               *xml = (text && r.finish()) ? std::string{*text} : std::string{};
                           })
                    .has_value());
        client_bus->sync();
        return xml;
    }

    [[nodiscard]] std::string arguments() const { return read_file(dir.path / "args"); }
};

}  // namespace

TEST_CASE("portal: OpenFile's options as the picker follows them") {
    const portal::Filter images{
        .label = "Images",
        .rules = {{0U, "*.jpg"}, {1U, "image/*"}, {7U, "odd"}},
    };
    const portal::Filter text{.label = "Text", .rules = {{1U, "text/plain"}}};
    const auto parsed =
        parse_call(portal::ChooserMethod::open_file, kHandle, "Open a Photo", "wayland:abc",
                   [&](dbus::Writer& w) {
                       write_opt_bool(w, "multiple", true);
                       write_opt_path_bytes(w, "current_folder", "/home/me/Pictures");
                       write_opt_string(w, "accept_label", "_Open");
                       write_opt_filters(w, {images, text});
                       write_opt_current_filter(w, text);
                   });
    REQUIRE(parsed.has_value());
    const portal::PickRequest& request = parsed->request;
    CHECK(request.title == "Open a Photo");
    CHECK(request.multiple);
    CHECK_FALSE(request.directory);
    CHECK(request.folder == "/home/me/Pictures");
    CHECK(request.parent_window == "wayland:abc");
    CHECK(request.accept_label == "_Open");
    REQUIRE(request.filters.size() == 2);
    CHECK(request.filter == std::optional<std::size_t>{1});

    const nordend::fs::FileFilter ours = portal::file_filter(images);
    CHECK(ours.label == "Images");
    CHECK(ours.globs == std::vector<std::string>{"*.jpg"});
    CHECK(ours.types == std::vector<std::string>{"image/*"});  // rule 7 is no kind we know

    const std::vector<std::string> expected{
        "--pick",           "--multiple", "--title",  "Open a Photo",
        "--accept-label",   "_Open",      "--filter", "Images",
        "--glob",           "*.jpg",      "--mime",   "image/*",
        "--filter",         "Text",       "--mime",   "text/plain",
        "--current-filter", "1",          "--parent", "wayland:abc",
        "/home/me/Pictures"};
    CHECK(portal::picker_arguments(request) == expected);

    SUBCASE("nothing asked: one file, the picker's own folder and title") {
        const auto plain = parse_call(portal::ChooserMethod::open_file, kHandle, "", "");
        REQUIRE(plain.has_value());
        CHECK_FALSE(plain->request.multiple);
        CHECK(plain->request.folder.empty());
        CHECK(portal::picker_arguments(plain->request) == std::vector<std::string>{"--pick"});
    }
    SUBCASE("options of another type, and folders that are not absolute paths, are left out") {
        const auto left = parse_call(
            portal::ChooserMethod::open_file, kHandle, "", "x11:42", [](dbus::Writer& w) {
                write_opt_string(w, "multiple", "yes");
                write_opt_u32(w, "directory", 1U);
                write_opt_path_bytes(w, "current_folder", "relative/folder");
            });
        REQUIRE(left.has_value());
        CHECK(left->request.parent_window.empty());  // X11 windows: not ours to follow
        CHECK_FALSE(left->request.multiple);
        CHECK_FALSE(left->request.directory);
        CHECK(left->request.folder.empty());

        const auto as_string = parse_call(
            portal::ChooserMethod::open_file, kHandle, "", "x11:42",
            [](dbus::Writer& w) { write_opt_string(w, "current_folder", "/as/a/string"); });
        REQUIRE(as_string.has_value());
        CHECK(as_string->request.folder.empty());
    }
    SUBCASE("folders") {
        const auto folder =
            parse_call(portal::ChooserMethod::open_file, kHandle, "", "",
                       [](dbus::Writer& w) { write_opt_bool(w, "directory", true); });
        REQUIRE(folder.has_value());
        CHECK(folder->request.directory);
        CHECK(portal::picker_arguments(folder->request) ==
              std::vector<std::string>{"--pick", "--folders"});
    }
    SUBCASE("a current filter without a list is the only one; one not in the list is left out") {
        const auto one = parse_call(portal::ChooserMethod::open_file, kHandle, "", "",
                                    [&](dbus::Writer& w) { write_opt_current_filter(w, text); });
        REQUIRE(one.has_value());
        REQUIRE(one->request.filters.size() == 1);
        CHECK(one->request.filter == std::optional<std::size_t>{0});

        const auto kept =
            parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [&](dbus::Writer& w) {
                write_opt_filters(w, {images});
                write_opt_current_filter(w, text);
            });
        REQUIRE(kept.has_value());
        CHECK(kept->request.filters.size() == 1);
        CHECK_FALSE(kept->request.filter);
    }
}

TEST_CASE("portal: SaveFile's and SaveFiles's options") {
    const auto first =
        parse_call(portal::ChooserMethod::save_file, kHandle, "Save", "", [](dbus::Writer& w) {
            write_opt_path_bytes(w, "current_file", "/home/me/notes/today.txt");
        });
    REQUIRE(first.has_value());
    CHECK(first->request.save);
    CHECK(first->request.name == "today.txt");  // the file being saved again, in its folder
    CHECK(first->request.folder == "/home/me/notes");

    const auto second =
        parse_call(portal::ChooserMethod::save_file, kHandle, "Save", "", [](dbus::Writer& w) {
            write_opt_path_bytes(w, "current_file", "/home/me/notes/today.txt");
            write_opt_string(w, "current_name", "copy.txt");
            write_opt_path_bytes(w, "current_folder", "/tmp");
        });
    REQUIRE(second.has_value());
    CHECK(second->request.name == "copy.txt");
    CHECK(second->request.folder == "/tmp");

    // A name with a path in it keeps its last part.
    const auto odd = parse_call(
        portal::ChooserMethod::save_file, kHandle, "", "",
        [](dbus::Writer& w) { write_opt_string(w, "current_name", "../../etc/passwd"); });
    REQUIRE(odd.has_value());
    CHECK(odd->request.name == "passwd");

    const auto files =
        parse_call(portal::ChooserMethod::save_files, kHandle, "", "",
                   [](dbus::Writer& w) { write_opt_files(w, {"a.jpg", "/x/b.jpg", "..", ""}); });
    REQUIRE(files.has_value());
    CHECK(files->request.save);
    CHECK(files->request.files == std::vector<std::string>{"a.jpg", "b.jpg"});
}

TEST_CASE("portal: untrusted caller limits reject oversized or colliding requests") {
    // Handle cannot collide with the FileChooser object path or root.
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, portal::kObjectPath, "", ""));
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, "/", "", ""));

    // Oversized title rejected.
    const std::string long_title(portal::kMaxStringBytes + 1, 'a');
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, long_title, ""));

    // Oversized path option rejected.
    const std::string long_path = "/" + std::string(portal::kMaxPathBytes + 1, 'x');
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [&](dbus::Writer& w) {
        write_opt_path_bytes(w, "current_folder", long_path);
    }));

    // Too many options rejected.
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [](dbus::Writer& w) {
        for (std::size_t i = 0; i <= portal::kMaxOptions; ++i) {
            write_opt_bool(w, "k" + std::to_string(i), true);
        }
    }));

    // Too many filters rejected.
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [](dbus::Writer& w) {
        std::vector<portal::Filter> too_many;
        too_many.reserve(portal::kMaxFilters + 1);
        for (std::size_t i = 0; i <= portal::kMaxFilters; ++i) {
            too_many.push_back(portal::Filter{.label = "F", .rules = {}});
        }
        write_opt_filters(w, too_many);
    }));

    // Too many choices rejected.
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [](dbus::Writer& w) {
        std::vector<portal::Choice> too_many;
        too_many.reserve(portal::kMaxChoices + 1);
        for (std::size_t i = 0; i <= portal::kMaxChoices; ++i) {
            too_many.push_back(
                portal::Choice{.id = "c", .label = "C", .options = {}, .selected = ""});
        }
        write_opt_choices(w, too_many);
    }));

    // Combined picker argv budget (kMaxTotalArgsBytes = 256 KiB) rejected even when every
    // individual count and string length stays within its own cap.
    CHECK_FALSE(parse_call(portal::ChooserMethod::open_file, kHandle, "", "", [](dbus::Writer& w) {
        const std::string pattern(2500, 'a');
        std::vector<portal::Filter> filters;
        filters.reserve(portal::kMaxFilters);
        for (std::size_t i = 0; i < portal::kMaxFilters; ++i) {
            filters.push_back(
                portal::Filter{.label = "F", .rules = {{0U, pattern}, {1U, pattern}}});
        }
        write_opt_filters(w, filters);
    }));
}

TEST_CASE("portal: the picker's output and status make the answer") {
    const std::string output = "a stray line\nfile:///home/me/a%20b.jpg\nfile:///home/me/c.ORF\n";
    portal::PickResult chosen = portal::pick_result(output, exited(0));
    CHECK(chosen.response == portal::kResponseOk);
    CHECK(chosen.uris ==
          std::vector<std::string>{"file:///home/me/a%20b.jpg", "file:///home/me/c.ORF"});
    CHECK(portal::pick_result(output + "filter:1\n", exited(0)).filter ==
          std::optional<std::size_t>{1});
    CHECK_FALSE(portal::pick_result(output + "filter:x\n", exited(0)).filter);
    CHECK_FALSE(portal::pick_result("filter:1\n", exited(0)).filter);  // a cancel has none
    CHECK(portal::pick_result(output + "choice:enc=a=b\nchoice:bad\n", exited(0)).choices ==
          std::vector<std::pair<std::string, std::string>>{{"enc", "a=b"}});
    // The last line without its newline still counts.
    CHECK(portal::pick_result("file:///x", exited(0)).uris ==
          std::vector<std::string>{"file:///x"});

    CHECK(portal::pick_result("", exited(0)).response == portal::kResponseCancelled);
    // 1 is nordend's error (no display, say), not a cancel.
    CHECK(portal::pick_result("", exited(1)).response == portal::kResponseOther);
    CHECK(portal::pick_result("", SIGTERM).response == portal::kResponseCancelled);
    // URIs from a picker that did not end well are not trusted.
    const portal::PickResult crashed = portal::pick_result(output, SIGSEGV);
    CHECK(crashed.response == portal::kResponseOther);
    CHECK(crashed.uris.empty());
    CHECK(portal::pick_result(output, exited(2)).response == portal::kResponseOther);
    CHECK(portal::pick_result(output, exited(1)).response == portal::kResponseOther);
}

TEST_CASE("portal: OpenFile on the bus runs the picker and answers with its choice") {
    const int fds_before = count_open_fds();
    {
        Round round;
        if (!round.daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        SUBCASE("a choice") {
            round.start("printf 'file:///tmp/a%%20b.jpg\\nfile:///tmp/c.txt\\n'");
            bool idle = false;
            round.chooser->set_idle_handler(50ms, [&idle] { idle = true; });
            const auto answer = round.call("OpenFile", kHandle, [](dbus::Writer& w) {
                write_opt_bool(w, "multiple", true);
                write_opt_path_bytes(w, "current_folder", "/tmp");
            });
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK_FALSE(answer->has_error);
            CHECK(answer->response == portal::kResponseOk);
            CHECK(answer->uris ==
                  std::vector<std::string>{"file:///tmp/a%20b.jpg", "file:///tmp/c.txt"});
            CHECK(round.arguments() == "--pick\n--multiple\n--title\nOpen a Photo\n/tmp\n");
            CHECK(round.chooser->pending() == 0);
            // Nothing more asked: the service may go.
            CHECK(run_until(round.loop, [&] { return idle; }));
        }
        SUBCASE("Escape in the picker: nothing printed") {
            round.start("exit 0");
            const auto answer = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseCancelled);
            CHECK(answer->uris.empty());
        }
        SUBCASE("a picker that crashes") {
            // SIGKILL, not SIGSEGV: tests non-SIGTERM signal death without triggering core dumps.
            round.start("printf 'file:///tmp/half\\n'; kill -KILL $$");
            const auto answer = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseOther);
            CHECK(answer->uris.empty());
        }
        SUBCASE("no picker to start") {
            round.start_with(round.dir.path / "missing");
            const auto answer = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseOther);
            CHECK(round.chooser->pending() == 0);
        }
        SUBCASE("the application closes the request: the picker is closed, the answer a cancel") {
            round.start("exec sleep 30");
            const auto answer = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] {
                return round.chooser->pending() == 1 &&
                       std::filesystem::exists(round.dir.path / "args");
            }));
            CHECK_FALSE(answer->arrived);
            round.close(kHandle);
            const auto before = std::chrono::steady_clock::now();
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(std::chrono::steady_clock::now() - before < 2s);  // SIGTERM, not the kill later
            CHECK(answer->response == portal::kResponseCancelled);
            CHECK(round.chooser->pending() == 0);
        }
        SUBCASE("concurrent request cap rejects requests past kMaxPendingRequests") {
            round.start_quiet("exec sleep 30");
            std::vector<std::shared_ptr<DecodedReply>> answers;
            answers.reserve(portal::kMaxPendingRequests);
            for (std::size_t i = 0; i < portal::kMaxPendingRequests; ++i) {
                answers.push_back(round.call(
                    "OpenFile",
                    "/org/freedesktop/portal/desktop/request/1_42/r" + std::to_string(i)));
            }
            REQUIRE(run_until(round.loop, [&] {
                return round.chooser->pending() == portal::kMaxPendingRequests;
            }));
            const auto overflow =
                round.call("OpenFile", "/org/freedesktop/portal/desktop/request/1_42/overflow");
            REQUIRE(run_until(round.loop, [&] { return overflow->arrived; }));
            CHECK_FALSE(overflow->has_error);
            CHECK(overflow->response == portal::kResponseOther);
            CHECK(round.chooser->pending() == portal::kMaxPendingRequests);
            for (std::size_t i = 0; i < portal::kMaxPendingRequests; ++i) {
                round.close("/org/freedesktop/portal/desktop/request/1_42/r" + std::to_string(i));
            }
            REQUIRE(run_until(round.loop, [&] {
                return round.chooser->pending() == 0 &&
                       std::ranges::all_of(answers, [](const auto& item) { return item->arrived; });
            }));
        }
        SUBCASE("Request.Close from another connection is denied; owner closes cleanly") {
            round.start("exec sleep 30");
            const auto answer = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] {
                return round.chooser->pending() == 1 &&
                       std::filesystem::exists(round.dir.path / "args");
            }));

            const dbus::Address address{
                .kind = dbus::AddressKind::unix_path,
                .target = round.socket.string(),
                .guid = {},
            };
            auto other = dbus::Connection::connect(address);
            REQUIRE(other.has_value());
            DbusLoop other_bus{round.loop, **other, "intruder"};

            bool intruder_done = false;
            std::string intruder_error;
            const dbus::CallParams close_params{
                .destination = portal::kBusName,
                .path = kHandle,
                .interface = portal::kRequest,
                .member = "Close",
            };
            REQUIRE((*other)
                        ->call(close_params,
                               [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                   intruder_done = true;
                                   if (!reply) {
                                       intruder_error = reply.error().name;
                                   }
                               })
                        .has_value());
            other_bus.sync();
            REQUIRE(run_until(round.loop, [&] { return intruder_done; }));
            CHECK(intruder_error == "org.freedesktop.DBus.Error.AccessDenied");
            CHECK(round.chooser->pending() == 1);
            CHECK_FALSE(answer->arrived);

            (*other)->set_lost_handler({});
            (*other)->close();

            round.close(kHandle);
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseCancelled);
            CHECK(round.chooser->pending() == 0);
        }
        SUBCASE("invalid arguments return InvalidArgs and Introspect tracks active requests") {
            round.start_quiet("exec sleep 30");
            const auto bad = round.call("OpenFile", portal::kObjectPath);
            REQUIRE(run_until(round.loop, [&] { return bad->arrived; }));
            CHECK(bad->has_error);
            CHECK(bad->error_name == "org.freedesktop.DBus.Error.InvalidArgs");
            CHECK(round.chooser->pending() == 0);

            const auto active = round.call("OpenFile", kHandle);
            REQUIRE(run_until(round.loop, [&] { return round.chooser->pending() == 1; }));

            const auto during = round.introspect(portal::kObjectPath);
            REQUIRE(run_until(round.loop, [&] { return during->has_value(); }));
            CHECK(during->value_or("").contains("org.freedesktop.impl.portal.FileChooser"));
            CHECK(during->value_or("").contains("<node name=\"request\"/>"));

            round.close(kHandle);
            REQUIRE(run_until(round.loop, [&] { return active->arrived; }));
            CHECK(round.chooser->pending() == 0);

            const auto after = round.introspect(portal::kObjectPath);
            REQUIRE(run_until(round.loop, [&] { return after->has_value(); }));
            CHECK_FALSE(after->value_or("").contains("<node name=\"request\"/>"));
        }
        SUBCASE("the filter in use comes back as current_filter") {
            round.start("printf 'file:///tmp/notes.txt\\nfilter:1\\n'");
            const portal::Filter images{.label = "Images", .rules = {{1U, "image/*"}}};
            const portal::Filter text{.label = "Text", .rules = {{1U, "text/plain"}}};
            const auto answer = round.call("OpenFile", kHandle, [&](dbus::Writer& w) {
                write_opt_filters(w, {images, text});
            });
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseOk);
            REQUIRE(answer->has_current_filter);
            CHECK(answer->current_filter == text);
        }
        SUBCASE("folders go to the picker") {
            round.start("printf 'file:///tmp\\n'");
            const auto folder = round.call(
                "OpenFile", kHandle, [](dbus::Writer& w) { write_opt_bool(w, "directory", true); });
            REQUIRE(run_until(round.loop, [&] { return folder->arrived; }));
            CHECK(folder->response == portal::kResponseOk);
            CHECK(round.arguments() == "--pick\n--folders\n--title\nOpen a Photo\n");
        }
        SUBCASE("SaveFile: the name proposed, the choices answered as the picker left them") {
            round.start(R"(printf 'file:///tmp/sea.txt\nchoice:enc=latin1\nchoice:stranger=1\n')");
            const auto answer = round.call("SaveFile", kHandle, [](dbus::Writer& w) {
                write_opt_string(w, "current_name", "notes.txt");
                write_opt_choices(w, {portal::Choice{
                                         .id = "enc",
                                         .label = "Encoding",
                                         .options = {{"utf8", "UTF-8"}, {"latin1", "Latin-1"}},
                                         .selected = "utf8",
                                     }});
            });
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseOk);
            CHECK(answer->uris == std::vector<std::string>{"file:///tmp/sea.txt"});
            // Only the application's own ids come back.
            CHECK(answer->choices == std::vector<portal::ChoiceOption>{{"enc", "latin1"}});
            CHECK(round.arguments() ==
                  "--pick\n--title\nOpen a Photo\n--save\n--name\nnotes.txt\n--choice\nenc\n"
                  "Encoding\nutf8\n--option\nutf8\nUTF-8\n--option\nlatin1\nLatin-1\n");
        }
        SUBCASE("SaveFiles: the names, saved into the folder chosen") {
            round.start("printf 'file:///tmp/a.jpg\\nfile:///tmp/b.jpg\\n'");
            const auto answer = round.call("SaveFiles", kHandle, [](dbus::Writer& w) {
                write_opt_files(w, {"a.jpg", "/elsewhere/b.jpg"});
            });
            REQUIRE(run_until(round.loop, [&] { return answer->arrived; }));
            CHECK(answer->response == portal::kResponseOk);
            CHECK(answer->uris.size() == 2);
            CHECK(round.arguments() ==
                  "--pick\n--title\nOpen a Photo\n--save\n--file\na.jpg\n--file\nb.jpg\n");
        }
    }
    const int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before);
    }
}
