#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "network_shares.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/gvfs.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/network_auth_card.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
namespace fs = std::filesystem;
using nordend::app::make_network_shares;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::fs::Place;
using nordend::platform::DbusLoop;
using nordend::platform::Gvfs;
using nordend::platform::GvfsMountSpec;
using nordend::platform::GvfsPasswordFlags;
using nordend::platform::LazyGvfs;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::NetworkAuthCard;
using nordend::views::NetworkShares;

namespace {

constexpr std::string_view kGvfsDaemonName = "org.gtk.vfs.Daemon";
constexpr std::string_view kMountTrackerPath = "/org/gtk/vfs/mounttracker";
constexpr std::string_view kMountTrackerIface = "org.gtk.vfs.MountTracker";
constexpr std::string_view kMountIface = "org.gtk.vfs.Mount";
constexpr std::string_view kMountOpIface = "org.gtk.vfs.MountOperation";

constexpr std::string_view kGioBusy =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code26";
constexpr std::string_view kGioFailedHandled =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code30";

bool run_until(EventLoop& loop, const std::function<bool()>& done,
               std::chrono::milliseconds limit = 5000ms) {
    if (done()) {
        return true;
    }
    const auto poll = loop.add_timer(5ms, 5ms, [&] {
        if (done()) {
            loop.quit(0);
        }
    });
    const auto stop = loop.add_timer(limit, 0ms, [&] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(stop);
    return done();
}

nordend::ui::KeyEvent make_key(xkb_keysym_t keysym, std::string text = {},
                               nordend::ui::Modifiers mods = {}) {
    nordend::ui::KeyEvent ev;
    ev.keysym = keysym;
    ev.text = std::move(text);
    ev.modifiers = mods;
    return ev;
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

std::string bytes_text(std::span<const std::byte> bytes) {
    const auto nul = std::ranges::find(bytes, std::byte{0});
    const auto len = static_cast<std::size_t>(nul - bytes.begin());
    std::string out(len, '\0');
    if (len > 0) {
        std::memcpy(out.data(), bytes.data(), len);
    }
    return out;
}

void write_spec(dbus::Writer& w, const GvfsMountSpec& spec) {
    REQUIRE(w.open_struct().has_value());
    REQUIRE(
        w.bytes(nul_bytes(spec.mount_prefix.empty() ? std::string_view{"/"} : spec.mount_prefix))
            .has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    for (const auto& [k, v] : spec.items) {
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(k).has_value());
        REQUIRE(w.open_variant("ay").has_value());
        REQUIRE(w.bytes(nul_bytes(v)).has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

GvfsMountSpec read_spec(dbus::Reader& reader) {
    GvfsMountSpec spec;
    REQUIRE(reader.enter_struct().has_value());
    const auto prefix = reader.bytes();
    REQUIRE(prefix.has_value());
    spec.mount_prefix = bytes_text(*prefix);
    REQUIRE(reader.enter_array().has_value());
    while (!reader.at_end()) {
        REQUIRE(reader.enter_dict_entry().has_value());
        const auto key = reader.string();
        REQUIRE(key.has_value());
        const auto sig = reader.enter_variant();
        REQUIRE(sig.has_value());
        REQUIRE(*sig == "ay");
        const auto val = reader.bytes();
        REQUIRE(val.has_value());
        spec.items.emplace_back(std::string{*key}, bytes_text(*val));
        REQUIRE(reader.leave().has_value());
        REQUIRE(reader.leave().has_value());
    }
    REQUIRE(reader.leave().has_value());
    REQUIRE(reader.leave().has_value());
    std::ranges::sort(spec.items, {}, &std::pair<std::string, std::string>::first);
    return spec;
}

struct WireMount {
    std::string dbus_id{":1.99"};
    std::string object_path{"/org/gtk/vfs/mount/1"};
    std::string display_name{"photos on nas"};
    std::string stable_name{"smb-share:server=nas,share=photos"};
    std::string fuse_mountpoint;
    GvfsMountSpec spec;
};

void write_wire_mount(dbus::Writer& w, const WireMount& m) {
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.string(m.dbus_id).has_value());
    REQUIRE(w.object_path(m.object_path).has_value());
    REQUIRE(w.string(m.display_name).has_value());
    REQUIRE(w.string(m.stable_name).has_value());
    REQUIRE(w.string("").has_value());
    REQUIRE(w.string("folder-remote").has_value());
    REQUIRE(w.string("folder-remote-symbolic").has_value());
    REQUIRE(w.string("utf-8").has_value());
    REQUIRE(w.boolean(true).has_value());
    REQUIRE(w.bytes(nul_bytes(m.fuse_mountpoint)).has_value());
    write_spec(w, m.spec);
    REQUIRE(w.bytes(nul_bytes("/")).has_value());
    REQUIRE(w.close().has_value());
}

GvfsMountSpec smb_spec(std::string_view server, std::string_view share,
                       std::string_view user = {}) {
    GvfsMountSpec spec;
    spec.mount_prefix = "/";
    spec.set("type", "smb-share");
    spec.set("server", std::string{server});
    spec.set("share", std::string{share});
    if (!user.empty()) {
        spec.set("user", std::string{user});
    }
    return spec;
}

struct MiniGvfsd {
    struct MountCall {
        std::uint32_t serial{0};
        std::string sender;
        GvfsMountSpec spec;
        std::string op_dbus_id;
        std::string op_path;
    };

    std::unique_ptr<dbus::Connection> conn;
    std::unique_ptr<DbusLoop> bus;
    std::vector<WireMount> mounts;
    int list_calls{0};
    int mount_calls{0};
    int unmount_calls{0};
    std::string unmount_error_name;
    std::string unmount_error_msg;
    std::function<void(MountCall)> on_mount;

    MiniGvfsd(EventLoop& loop, const dbus::Address& addr) {
        auto c = dbus::Connection::connect(addr);
        REQUIRE(c.has_value());
        conn = std::move(*c);
        const auto deadline = dbus::Connection::Clock::now() + 5s;
        REQUIRE(dbus::run_until(*conn, [&] { return conn->ready(); }, deadline));
        const auto rep =
            dbus::request_name(*conn, kGvfsDaemonName, dbus::kRequestNameDoNotQueue, deadline);
        REQUIRE(rep.has_value());
        REQUIRE(dbus::is_name_acquired(*rep));
        conn->set_method_call_handler(
            [this](dbus::ReceivedMessage msg) { handle(std::move(msg)); });
        bus = std::make_unique<DbusLoop>(loop, *conn, "mini-gvfsd");
    }

    ~MiniGvfsd() {
        bus.reset();
        conn.reset();
    }

    MiniGvfsd(const MiniGvfsd&) = delete;
    MiniGvfsd& operator=(const MiniGvfsd&) = delete;

    [[nodiscard]] std::string unique_name() const { return std::string{conn->unique_name()}; }

    void reply_ok(const MountCall& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void reply_error(const MountCall& call, std::string_view err_name, std::string_view msg) const {
        dbus::Writer body;
        REQUIRE(body.string(msg).has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        hdr.error_name = err_name;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_signal(std::string_view member, const WireMount& m) const {
        dbus::Writer body;
        write_wire_mount(body, m);
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kMountTrackerPath;
        hdr.interface = kMountTrackerIface;
        hdr.member = member;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void ask_password(const MountCall& call, std::string_view prompt, std::string_view def_user,
                      std::string_view def_domain, std::uint32_t flags,
                      dbus::Connection::CallCallback on_reply) const {
        dbus::Writer body;
        REQUIRE(body.string(prompt).has_value());
        REQUIRE(body.string(def_user).has_value());
        REQUIRE(body.string(def_domain).has_value());
        REQUIRE(body.uint32(flags).has_value());
        const dbus::CallParams params{.destination = call.op_dbus_id,
                                      .path = call.op_path,
                                      .interface = kMountOpIface,
                                      .member = "AskPassword"};
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

    void ask_question(const MountCall& call, std::string_view prompt,
                      const std::vector<std::string>& choices,
                      dbus::Connection::CallCallback on_reply) const {
        dbus::Writer body;
        REQUIRE(body.string(prompt).has_value());
        REQUIRE(body.open_array("s").has_value());
        for (const std::string& choice : choices) {
            REQUIRE(body.string(choice).has_value());
        }
        REQUIRE(body.close().has_value());
        const dbus::CallParams params{.destination = call.op_dbus_id,
                                      .path = call.op_path,
                                      .interface = kMountOpIface,
                                      .member = "AskQuestion"};
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

private:
    void handle(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if (h.interface == kMountTrackerIface && h.member == "ListMounts2") {
            ++list_calls;
            dbus::Writer body;
            REQUIRE(body.open_array("(sossssssbay(aya{sv})ay)").has_value());
            for (const WireMount& m : mounts) {
                write_wire_mount(body, m);
            }
            REQUIRE(body.close().has_value());
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_return;
            hdr.reply_serial = h.serial;
            hdr.destination = h.sender;
            REQUIRE(conn->send(hdr, body).has_value());
            bus->sync();
            return;
        }
        if (h.interface == kMountTrackerIface && h.member == "MountLocation") {
            ++mount_calls;
            dbus::Reader r = msg.reader();
            MountCall call;
            call.serial = h.serial;
            call.sender = std::string{h.sender};
            call.spec = read_spec(r);
            REQUIRE(r.enter_struct().has_value());
            const auto op_id = r.string();
            const auto op_path = r.object_path();
            REQUIRE(op_id.has_value());
            REQUIRE(op_path.has_value());
            call.op_dbus_id.assign(*op_id);
            call.op_path.assign(*op_path);
            if (on_mount) {
                on_mount(std::move(call));
            }
            return;
        }
        if (h.interface == kMountIface && h.member == "Unmount") {
            ++unmount_calls;
            if (!unmount_error_name.empty()) {
                dbus::Writer body;
                REQUIRE(body.string(unmount_error_msg).has_value());
                dbus::Header hdr{};
                hdr.type = dbus::MessageType::error;
                hdr.reply_serial = h.serial;
                hdr.destination = h.sender;
                hdr.error_name = unmount_error_name;
                REQUIRE(conn->send(hdr, body).has_value());
            } else {
                dbus::Header hdr{};
                hdr.type = dbus::MessageType::method_return;
                hdr.reply_serial = h.serial;
                hdr.destination = h.sender;
                REQUIRE(conn->send(hdr).has_value());
            }
            bus->sync();
        }
    }
};

}  // namespace

TEST_CASE("network bookmarks: parsing strips password, skips unknown schemes, deduplicates") {
    const std::string text =
        "file:///home/me/Work Work\n"
        "smb://alice:topsecret@nas.local/photos Family Photos\n"
        "smb://alice@nas.local/photos Duplicate Label\n"
        "sftp://backup.example.com/srv/data\n"
        "ssh://dev@git.local/\n"
        "ftp://ftp.example.com/pub\n"
        "ftps://secure.example.com/files\n"
        "ftpis://implicit.example.com/in\n"
        "dav://plain.example.com/webdav\n"
        "davs://cloud.example.com/remote.php/dav/files/alice/ Nextcloud\n"
        "http://ignored.example.com/page\n"
        "mtp://phone/Internal\n"
        "smb://bad%00host/share\n"
        "\n";

    // Local bookmarks stay untouched.
    const std::vector<Place> local = nordend::fs::parse_bookmarks(text);
    REQUIRE(local.size() == 1);
    CHECK(local[0].label == "Work");

    const std::vector<Place> net = nordend::fs::parse_network_bookmarks(text);
    REQUIRE(net.size() == 8);
    for (const Place& p : net) {
        CHECK(p.section == Place::Section::network);
        CHECK(p.icon == "server");
        CHECK(p.path.empty());
        CHECK_FALSE(p.network.mounted);
        CHECK_FALSE(p.network.connecting);
    }

    // Password stripped from URI, label kept, duplicate skipped.
    CHECK(net[0].label == "Family Photos");
    CHECK(net[0].network.uri == "smb://alice@nas.local/photos");
    CHECK(net[0].network.uri.find("topsecret") == std::string::npos);
    CHECK(net[0].network.scheme == "smb");
    CHECK(net[0].network.host == "nas.local");

    // Without label: share and server (or just server when path is root).
    CHECK(net[1].label == "data on backup.example.com");
    CHECK(net[1].network.scheme == "sftp");
    CHECK(net[2].label == "git.local");
    CHECK(net[2].network.scheme == "ssh");
    CHECK(net[3].label == "pub on ftp.example.com");
    CHECK(net[3].network.scheme == "ftp");
    CHECK(net[4].label == "files on secure.example.com");
    CHECK(net[4].network.scheme == "ftps");
    CHECK(net[5].label == "in on implicit.example.com");
    CHECK(net[5].network.scheme == "ftpis");
    CHECK(net[6].label == "webdav on plain.example.com");
    CHECK(net[6].network.scheme == "dav");
    CHECK(net[7].label == "Nextcloud");
    CHECK(net[7].network.scheme == "davs");
}

TEST_CASE("network bookmarks: move, rename and remove preserve other lines and raw URI") {
    const std::string text =
        "file:///a Alpha\n"
        "smb://alice:secret@nas/photos Photos\n"
        "http://keep.example.com/ Custom\n"
        "file:///b Beta\n"
        "sftp://host/data\n"
        "\n"
        "davs://cloud.example.com/files Cloud\n";

    // Move within NETWORK section leaves file:// and http:// lines where they are.
    const auto moved_up = nordend::fs::move_network_bookmark(text, "sftp://host/data", -1);
    REQUIRE(moved_up.has_value());
    CHECK(*moved_up ==
          "file:///a Alpha\n"
          "sftp://host/data\n"
          "http://keep.example.com/ Custom\n"
          "file:///b Beta\n"
          "smb://alice:secret@nas/photos Photos\n"
          "\n"
          "davs://cloud.example.com/files Cloud\n");
    CHECK_FALSE(nordend::fs::move_network_bookmark(text, "smb://alice@nas/photos", -1));
    CHECK_FALSE(nordend::fs::move_network_bookmark(text, "davs://cloud.example.com/files", 1));

    // Rename preserves the exact URI token in the file and all other lines.
    const auto renamed =
        nordend::fs::rename_network_bookmark(text, "smb://alice@nas/photos", "NAS");
    REQUIRE(renamed.has_value());
    CHECK(*renamed ==
          "file:///a Alpha\n"
          "smb://alice:secret@nas/photos NAS\n"
          "http://keep.example.com/ Custom\n"
          "file:///b Beta\n"
          "sftp://host/data\n"
          "\n"
          "davs://cloud.example.com/files Cloud\n");

    // Empty label or default label removes the custom label.
    const auto cleared =
        nordend::fs::rename_network_bookmark(*renamed, "smb://alice@nas/photos", "");
    REQUIRE(cleared.has_value());
    CHECK(cleared->find("smb://alice:secret@nas/photos\n") != std::string::npos);

    // Remove deletes only matching network lines; file:// and unknown lines stay.
    const auto removed = nordend::fs::remove_network_bookmark(text, "smb://alice@nas/photos");
    REQUIRE(removed.has_value());
    CHECK(*removed ==
          "file:///a Alpha\n"
          "http://keep.example.com/ Custom\n"
          "file:///b Beta\n"
          "sftp://host/data\n"
          "\n"
          "davs://cloud.example.com/files Cloud\n");
}

TEST_CASE(
    "network places: zero cost without network bookmarks; lazy Gvfs created only when needed") {
    const TempDir dir;
    const fs::path sock = dir.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = dir.path / "gvfs";
    fs::create_directories(gvfs_root);
    EventLoop loop;
    int changed = 0;
    LazyGvfs lazy{loop, [&] { ++changed; }, bus_addr, gvfs_root};

    const std::vector<Place> local_only{
        {.section = Place::Section::places, .label = "Home", .path = "/home/me", .icon = "home"},
        {.section = Place::Section::bookmarks,
         .label = "Work",
         .path = "/home/me/Work",
         .icon = "bookmark"},
        {.section = Place::Section::drives,
         .label = "File system",
         .path = "/",
         .icon = "server",
         .key = "filesystem"},
    };
    const std::vector<Place> out = lazy.apply(local_only);
    CHECK(out == local_only);
    CHECK_FALSE(lazy.has_client());

    // Once a network bookmark appears, the client is created without auto-starting gvfsd.
    std::vector<Place> with_net = local_only;
    with_net.push_back({.section = Place::Section::network,
                        .label = "Photos",
                        .path = {},
                        .icon = "server",
                        .network = {.uri = "smb://nas/photos",
                                    .scheme = "smb",
                                    .host = "nas",
                                    .default_label = "photos on nas"}});
    const std::vector<Place> applied = lazy.apply(with_net);
    CHECK(lazy.has_client());
    REQUIRE(applied.size() == 4);
    CHECK_FALSE(applied[3].network.mounted);
}

TEST_CASE(
    "network places: end-to-end connect, wrong then right password, single mount, disconnect, "
    "vanish") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    const fs::path share_dir = gvfs_root / "smb-share:server=nas,share=photos";
    const fs::path home_dir = root.path / "home";
    fs::create_directories(share_dir);
    fs::create_directories(home_dir);
    std::ofstream{share_dir / "pic.jpg"} << "data";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};

    std::vector<Place> base_places = {
        {.section = Place::Section::places,
         .label = "Home",
         .path = home_dir,
         .icon = "home",
         .key = "home"},
        {.section = Place::Section::network,
         .label = "Photos",
         .path = {},
         .icon = "server",
         .network = {.uri = "smb://nas/photos",
                     .scheme = "smb",
                     .host = "nas",
                     .default_label = "photos on nas"}},
    };
    std::function<void()> refresh_places;
    LazyGvfs lazy{loop,
                  [&] {
                      if (refresh_places) {
                          refresh_places();
                      }
                  },
                  bus_addr, gvfs_root};
    // Destroyed before lazy, which the shares it holds refer to.
    std::unique_ptr<Browser> browser;
    browser = std::make_unique<Browser>(
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {});
    browser->set_home_trash(root.path / "Trash");
    browser->set_network_shares(make_network_shares(lazy));
    refresh_places = [&] { browser->set_places(lazy.apply(base_places)); };
    browser->open(home_dir);
    browser->set_mode(Browser::Mode::grid);
    refresh_places();
    REQUIRE(run_until(loop, [&] { return !browser->loading() && daemon.list_calls >= 1; }));

    // Clicking the disconnected share starts one mount; second click does not start another.
    int password_prompts = 0;
    std::string received_pass_1;
    std::string received_pass_2;
    daemon.on_mount = [&](MiniGvfsd::MountCall call) {
        const auto ask_second = [&, call]() {
            daemon.ask_password(
                call, "Password required for share photos on nas", "", "WORKGROUP",
                static_cast<std::uint32_t>(
                    GvfsPasswordFlags::need_username | GvfsPasswordFlags::need_domain |
                    GvfsPasswordFlags::need_password | GvfsPasswordFlags::saving_supported),
                [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>& rep) {
                    REQUIRE(rep.has_value());
                    dbus::Reader r = rep->reader();
                    const auto handled = r.boolean();
                    const auto aborted = r.boolean();
                    const auto pw = r.string();
                    const auto user = r.string();
                    const auto domain = r.string();
                    REQUIRE(handled.has_value());
                    REQUIRE(aborted.has_value());
                    REQUIRE(pw.has_value());
                    REQUIRE(user.has_value());
                    REQUIRE(domain.has_value());
                    CHECK(*handled);
                    CHECK_FALSE(*aborted);
                    CHECK(*user == "bob");
                    CHECK(*domain == "CORP");
                    received_pass_2 = std::string{*pw};
                    WireMount mounted{.dbus_id = daemon.unique_name(),
                                      .object_path = "/org/gtk/vfs/mount/1",
                                      .display_name = "photos on nas",
                                      .stable_name = "smb-share:server=nas,share=photos",
                                      .fuse_mountpoint = share_dir.string(),
                                      .spec = smb_spec("nas", "photos", "bob")};
                    daemon.mounts = {mounted};
                    daemon.emit_signal("Mounted", mounted);
                    daemon.reply_ok(call);
                });
        };
        daemon.ask_password(call, "Password required for share photos on nas", "alice", "WORKGROUP",
                            static_cast<std::uint32_t>(GvfsPasswordFlags::need_username |
                                                       GvfsPasswordFlags::need_domain |
                                                       GvfsPasswordFlags::need_password |
                                                       GvfsPasswordFlags::saving_supported),
                            [&, call, ask_second](
                                const std::expected<dbus::ReceivedMessage, dbus::CallError>& rep) {
                                REQUIRE(rep.has_value());
                                dbus::Reader r = rep->reader();
                                const auto handled = r.boolean();
                                const auto aborted = r.boolean();
                                const auto pw = r.string();
                                REQUIRE(handled.has_value());
                                REQUIRE(aborted.has_value());
                                REQUIRE(pw.has_value());
                                CHECK(*handled);
                                CHECK_FALSE(*aborted);
                                received_pass_1 = std::string{*pw};
                                ++password_prompts;
                                ask_second();
                            });
    };

    const Place share_place = browser->sidebar().places().at(1);
    browser->open_place(share_place);
    // Second click while connecting must not start a second mount.
    browser->open_place(share_place);
    CHECK(browser->sidebar().places().at(1).network.connecting);

    REQUIRE(run_until(loop, [&] { return browser->network_auth_card().is_open(); }));
    CHECK(daemon.mount_calls == 1);
    CHECK(browser->network_auth_card().title() == "Connect to “nas”");

    // Edit user & domain, submit wrong password.
    const auto now = Browser::Clock::now();
    // Pre-filled user and domain -> focus starts on password; Shift+Tab to domain, then username.
    browser->key(make_key(XKB_KEY_ISO_Left_Tab), now);  // domain
    browser->key(make_key(XKB_KEY_a, {}, {.ctrl = true}), now);
    for (const char ch : std::string_view{"CORP"}) {
        browser->key(make_key(XKB_KEY_a, std::string{ch}), now);
    }
    browser->key(make_key(XKB_KEY_ISO_Left_Tab), now);  // username
    browser->key(make_key(XKB_KEY_a, {}, {.ctrl = true}), now);
    for (const char ch : std::string_view{"bob"}) {
        browser->key(make_key(XKB_KEY_a, std::string{ch}), now);
    }
    browser->key(make_key(XKB_KEY_Tab), now);  // domain
    browser->key(make_key(XKB_KEY_Tab), now);  // password
    for (const char ch : std::string_view{"wrong"}) {
        browser->key(make_key(XKB_KEY_a, std::string{ch}), now);
    }
    browser->key(make_key(XKB_KEY_Return), now);

    // Wait for second prompt: card stays open with user/domain kept and failure shown.
    REQUIRE(run_until(loop, [&] {
        return password_prompts == 1 && browser->network_auth_card().is_open() &&
               !browser->network_auth_card().is_busy();
    }));
    CHECK(received_pass_1 == "wrong");
    CHECK(browser->network_auth_card().username() == "bob");
    CHECK(browser->network_auth_card().domain() == "CORP");
    CHECK(browser->network_auth_card().typed() == 0);
    CHECK_FALSE(browser->network_auth_card().problem().empty());

    // Submit right password -> mounts and opens share_dir.
    for (const char ch : std::string_view{"right"}) {
        browser->key(make_key(XKB_KEY_a, std::string{ch}), now);
    }
    browser->key(make_key(XKB_KEY_Return), now);
    REQUIRE(run_until(loop, [&] {
        return !browser->network_auth_card().is_open() &&
               !browser->sidebar().places().at(1).network.connecting &&
               browser->sidebar().places().at(1).network.mounted &&
               browser->grid().folder()->path() == share_dir;
    }));
    CHECK(received_pass_2 == "right");

    // Busy unmount returns the same "in use" message as disks.
    daemon.unmount_error_name = std::string{kGioBusy};
    daemon.unmount_error_msg = "Target is busy";
    browser->unmount_network_place(browser->sidebar().places().at(1));
    REQUIRE(run_until(loop, [&] { return daemon.unmount_calls == 2; }));  // asked once more
    REQUIRE(run_until(
        loop, [&] { return browser->status_bar().message().find("in use") != std::string::npos; }));
    CHECK(daemon.unmount_calls == 2);
    // Leave moved the tab out of share_dir before calling unmount.
    CHECK(browser->grid().folder()->path() != share_dir);

    // Open share again, then simulate the share vanishing on its own (Unmounted signal).
    browser->open(share_dir);
    REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
    const WireMount vanished = daemon.mounts.front();
    daemon.mounts.clear();
    daemon.emit_signal("Unmounted", vanished);
    REQUIRE(run_until(loop, [&] {
        return !browser->sidebar().places().at(1).network.mounted &&
               static_cast<bool>(browser->grid().folder()->model().error());
    }));
    CHECK_FALSE(browser->grid().folder()->model().problem().empty());
}

TEST_CASE("network places: cancel while connecting and close window cancels mount") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    fs::create_directories(gvfs_root);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_network_shares(make_network_shares(lazy));
    browser.open(root.path);

    const Place share{.section = Place::Section::network,
                      .label = "FTP",
                      .path = {},
                      .icon = "server",
                      .network = {.uri = "ftp://ftp.example.com/pub",
                                  .scheme = "ftp",
                                  .host = "ftp.example.com",
                                  .default_label = "pub on ftp.example.com"}};
    browser.set_places({share});

    bool prompt_aborted = false;
    daemon.on_mount = [&](MiniGvfsd::MountCall call) {
        daemon.ask_password(
            call, "FTP password", "", "",
            static_cast<std::uint32_t>(GvfsPasswordFlags::need_password),
            [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>& rep) {
                REQUIRE(rep.has_value());
                dbus::Reader r = rep->reader();
                const auto handled = r.boolean();
                const auto aborted = r.boolean();
                REQUIRE(handled.has_value());
                REQUIRE(aborted.has_value());
                prompt_aborted = *handled && *aborted;
                daemon.reply_error(call, kGioFailedHandled, "cancelled");
            });
    };

    browser.open_place(share);
    REQUIRE(run_until(loop, [&] { return browser.network_auth_card().is_open(); }));
    // FTP triggers unencrypted warning.
    CHECK(browser.network_auth_card().unencrypted());
    CHECK_FALSE(browser.network_auth_card().warning().empty());

    // Closing the window cancels the in-flight connection and wipes the card.
    bool quit_called = false;
    browser.set_quit_handler([&] { quit_called = true; });
    browser.request_quit();
    CHECK(quit_called);
    CHECK_FALSE(browser.network_auth_card().is_open());
    CHECK_FALSE(browser.sidebar().places().at(0).network.connecting);
    REQUIRE(run_until(loop, [&] { return prompt_aborted; }));
}

TEST_CASE("network places: SSH host key prompt via Browser never accepts on Enter") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    fs::create_directories(gvfs_root);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_network_shares(make_network_shares(lazy));
    browser.open(root.path);

    const Place share{.section = Place::Section::network,
                      .label = "Backup",
                      .path = {},
                      .icon = "server",
                      .network = {.uri = "sftp://backup.local/srv",
                                  .scheme = "sftp",
                                  .host = "backup.local",
                                  .default_label = "srv on backup.local"}};
    browser.set_places({share});

    bool question_aborted = false;
    daemon.on_mount = [&](MiniGvfsd::MountCall call) {
        daemon.ask_question(
            call, "The identity of evil.host cannot be verified.\nSHA256: abcdef",
            {"Log In Anyway", "Cancel Log In"},
            [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>& rep) {
                REQUIRE(rep.has_value());
                dbus::Reader r = rep->reader();
                const auto handled = r.boolean();
                const auto aborted = r.boolean();
                REQUIRE(handled.has_value());
                REQUIRE(aborted.has_value());
                question_aborted = *handled && *aborted;
                daemon.reply_error(call, kGioFailedHandled, "cancelled");
            });
    };

    browser.open_place(share);
    REQUIRE(run_until(loop, [&] { return browser.network_auth_card().is_open(); }));
    CHECK(browser.network_auth_card().mode() == NetworkAuthCard::Mode::question);
    // Title shows bookmark server, never server text.
    CHECK(browser.network_auth_card().title() == "Connect to “backup.local”");
    // Enter must cancel, never accept.
    browser.key(make_key(XKB_KEY_Return), Browser::Clock::now());
    CHECK_FALSE(browser.network_auth_card().is_open());
    REQUIRE(run_until(loop, [&] { return question_aborted; }));
}

TEST_CASE("network places: menu actions, Copy Address without password, error messages") {
    const TempDir root;
    const fs::path share_dir = root.path / "share";
    fs::create_directories(share_dir);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.open(root.path);

    std::string copied_text;
    browser.set_system_clipboard({
        .offer =
            [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
                for (const auto& [mime, data] : formats) {
                    if (mime == "text/plain;charset=utf-8") {
                        copied_text = data;
                    }
                }
            },
        .clear = [] {},
        .owned = [] { return true; },
        .generation = [] { return std::uint64_t{1}; },
        .types = [] { return std::vector<std::string>{}; },
        .read = [](const std::string&, const nordend::views::SystemClipboard::Done&) {},
    });

    const Place p1{.section = Place::Section::network,
                   .label = "Photos",
                   .path = share_dir,
                   .icon = "server",
                   .network = {.uri = "smb://alice@nas/photos",
                               .scheme = "smb",
                               .host = "nas",
                               .default_label = "photos on nas",
                               .mount_point = share_dir,
                               .mounted = true,
                               .dbus_id = ":1.1",
                               .object_path = "/m/1"}};
    const Place p2{.section = Place::Section::network,
                   .label = "Cloud",
                   .path = {},
                   .icon = "server",
                   .network = {.uri = "davs://cloud.example.com/dav",
                               .scheme = "davs",
                               .host = "cloud.example.com",
                               .default_label = "dav on cloud.example.com"}};
    browser.set_places({p1, p2});

    // Check menu items for a mounted network place.
    browser.place_menu(p1, 20.0F, 20.0F);
    REQUIRE(browser.context_menu().is_open());
    const auto& items = browser.context_menu().items();
    const auto find_id = [&](std::string_view id) {
        return std::ranges::find(items, id, &nordend::views::MenuItem::id);
    };
    REQUIRE(find_id("open_network") != items.end());
    REQUIRE(find_id("open_network_tab") != items.end());
    REQUIRE(find_id("disconnect_network") != items.end());
    CHECK(find_id("disconnect_network")->enabled);
    REQUIRE(find_id("copy_network_address") != items.end());
    REQUIRE(find_id("rename_network") != items.end());
    REQUIRE(find_id("move_network_up") != items.end());
    CHECK_FALSE(find_id("move_network_up")->enabled);  // first in NETWORK
    REQUIRE(find_id("move_network_down") != items.end());
    CHECK(find_id("move_network_down")->enabled);
    REQUIRE(find_id("remove_network") != items.end());

    // Copy Address copies sanitized URI (no password).
    find_id("copy_network_address")->action();
    CHECK(copied_text == "smb://alice@nas/photos");

    // Actionable error messages for no_gvfs, no_fuse, no_backend, timeout, auth_failed.
    NetworkShares::ErrorKind next_err = NetworkShares::ErrorKind::no_gvfs;
    browser.set_network_shares({
        .mount = [&](std::string_view, NetworkShares::MountCallbacks,
                     const NetworkShares::Mounted& done) -> NetworkShares::MountId {
            done({}, {.kind = next_err, .message = "err"});
            return 0;
        },
        .cancel_mount = [](NetworkShares::MountId) {},
        .unmount = [](const std::string&, const std::string&, const NetworkShares::Done&) {},
    });

    const Place smb_unmounted{.section = Place::Section::network,
                              .label = "Photos",
                              .path = {},
                              .icon = "server",
                              .network = {.uri = "smb://nas/photos",
                                          .scheme = "smb",
                                          .host = "nas",
                                          .default_label = "photos on nas"}};
    browser.set_places({smb_unmounted});

    next_err = NetworkShares::ErrorKind::no_gvfs;
    browser.open_place(smb_unmounted);
    CHECK(browser.status_bar().message().find("gvfs") != std::string::npos);

    next_err = NetworkShares::ErrorKind::no_fuse;
    browser.open_place(smb_unmounted);
    CHECK(browser.status_bar().message().find("gvfs-fuse") != std::string::npos);

    next_err = NetworkShares::ErrorKind::no_backend;
    browser.open_place(smb_unmounted);
    CHECK(browser.status_bar().message().find("gvfs-smb") != std::string::npos);
    CHECK(browser.status_bar().message().find("gvfs-backends") != std::string::npos);

    next_err = NetworkShares::ErrorKind::timeout;
    browser.open_place(smb_unmounted);
    CHECK(browser.status_bar().message().find("did not respond") != std::string::npos);

    next_err = NetworkShares::ErrorKind::auth_failed;
    browser.open_place(smb_unmounted);
    CHECK(browser.status_bar().message().find("rejected") != std::string::npos);
}

TEST_CASE(
    "network places: already mounted by another app, busy transfer blocks disconnect, F2 and "
    "Alt+arrows") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    const fs::path share_dir = gvfs_root / "smb-share:server=nas,share=photos";
    const fs::path dest_dir = root.path / "dest";
    const fs::path bookmarks = root.path / "bookmarks";
    fs::create_directories(share_dir);
    fs::create_directories(dest_dir);
    std::ofstream{share_dir / "file.bin"} << "payload";
    std::ofstream{bookmarks} << "file://" << dest_dir.string() << " Dest\n"
                             << "smb://alice:pass@nas/photos Photos\n"
                             << "http://keep.example.com/ Keep\n"
                             << "davs://cloud.example.com/dav Cloud\n";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    // Already mounted before Nordend starts (e.g. by another program).
    daemon.mounts = {{.dbus_id = daemon.unique_name(),
                      .object_path = "/org/gtk/vfs/mount/1",
                      .display_name = "photos on nas",
                      .stable_name = "smb-share:server=nas,share=photos",
                      .fuse_mountpoint = share_dir.string(),
                      .spec = smb_spec("nas", "photos", "alice")}};

    std::function<void()> reload_places;
    LazyGvfs lazy{loop,
                  [&] {
                      if (reload_places) {
                          reload_places();
                      }
                  },
                  bus_addr, gvfs_root};
    // Destroyed before lazy, which the shares it holds refer to.
    std::unique_ptr<Browser> browser;
    browser = std::make_unique<Browser>(
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {});
    browser->set_home_trash(root.path / "Trash");
    browser->set_bookmarks_file(bookmarks);
    browser->set_network_shares(make_network_shares(lazy));
    reload_places = [&] {
        const std::string text = nordend::core::read_text_file(bookmarks).text;
        std::vector<Place> all = nordend::fs::parse_bookmarks(text);
        std::vector<Place> net = nordend::fs::parse_network_bookmarks(text);
        all.insert(all.end(), std::make_move_iterator(net.begin()),
                   std::make_move_iterator(net.end()));
        browser->set_places(lazy.apply(std::move(all)));
    };
    browser->set_places_reload(reload_places);
    reload_places();
    REQUIRE(run_until(loop, [&] {
        return browser->sidebar().places().size() == 3 &&
               browser->sidebar().places().at(1).network.mounted;
    }));
    CHECK(browser->sidebar().places().at(1).path == share_dir);

    // Open share and start a conflicting copy so a transfer is pending on the share path.
    std::ofstream{dest_dir / "file.bin"} << "existing";
    browser->open(share_dir);
    browser->set_mode(Browser::Mode::grid);
    REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
    browser->grid().folder()->select_name("file.bin");
    browser->take_selection(false);
    browser->open(dest_dir);
    REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
    browser->paste();
    REQUIRE(run_until(loop, [&] { return browser->conflict_dialog().is_open(); }));

    // Disconnect must be refused while a file operation uses the share.
    browser->unmount_network_place(browser->sidebar().places().at(1));
    CHECK(daemon.unmount_calls == 0);
    CHECK(browser->status_bar().message().find("cannot be disconnected") != std::string::npos);

    // Cancel the pending conflict and wait for transfers to finish.
    browser->cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser->transfers_pending() == 0; }));

    // F2 renames the network bookmark and Alt+Down moves it within NETWORK, leaving other lines.
    const auto now = Browser::Clock::now();
    browser->key(make_key(XKB_KEY_F6), now);
    browser->sidebar().set_cursor_to(browser->sidebar().places().at(1));
    browser->key(make_key(XKB_KEY_F2), now);
    REQUIRE(browser->sidebar().renaming());
    browser->key(make_key(XKB_KEY_a, {}, {.ctrl = true}), now);
    for (const char ch : std::string_view{"NAS"}) {
        browser->key(make_key(XKB_KEY_a, std::string{ch}), now);
    }
    browser->key(make_key(XKB_KEY_Return), now);
    REQUIRE(run_until(loop, [&] { return browser->sidebar().places().at(1).label == "NAS"; }));

    browser->key(make_key(XKB_KEY_Down, {}, {.alt = true}), now);
    REQUIRE(run_until(loop, [&] { return browser->sidebar().places().at(1).label == "Cloud"; }));
    const std::string saved = nordend::core::read_text_file(bookmarks).text;
    CHECK(saved.find("file://" + dest_dir.string() + " Dest\n") != std::string::npos);
    CHECK(saved.find("http://keep.example.com/ Keep\n") != std::string::npos);
    CHECK(saved.find("smb://alice:pass@nas/photos NAS\n") != std::string::npos);
}

TEST_CASE(
    "network places: concurrent auth prompts queue safely, isolate passwords, and handle cancels") {
    const TempDir root;
    const fs::path share_a = root.path / "share_a";
    const fs::path share_b = root.path / "share_b";
    const fs::path share_c = root.path / "share_c";
    fs::create_directories(share_a);
    fs::create_directories(share_b);
    fs::create_directories(share_c);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.open(root.path);

    struct FakeMount {
        NetworkShares::MountId id{0};
        std::string uri;
        NetworkShares::MountCallbacks callbacks;
        NetworkShares::Mounted done;
        bool cancelled{false};
    };

    NetworkShares::MountId next_id = 1;
    std::vector<FakeMount> mounts;
    auto find_mount = [&](std::string_view uri) -> FakeMount& {
        const auto it = std::ranges::find(mounts, uri, &FakeMount::uri);
        REQUIRE(it != mounts.end());
        return *it;
    };

    browser.set_network_shares({
        .mount = [&](std::string_view uri, NetworkShares::MountCallbacks callbacks,
                     NetworkShares::Mounted done) -> NetworkShares::MountId {
            const NetworkShares::MountId id = next_id++;
            mounts.push_back({.id = id,
                              .uri = std::string{uri},
                              .callbacks = std::move(callbacks),
                              .done = std::move(done)});
            return id;
        },
        .cancel_mount =
            [&](NetworkShares::MountId id) {
                if (const auto it = std::ranges::find(mounts, id, &FakeMount::id);
                    it != mounts.end()) {
                    it->cancelled = true;
                }
            },
        .unmount = [](const std::string&, const std::string&, const NetworkShares::Done&) {},
    });

    const Place place_a{.section = Place::Section::network,
                        .label = "Share A",
                        .path = {},
                        .icon = "server",
                        .network = {.uri = "smb://server-a/photos",
                                    .scheme = "smb",
                                    .host = "server-a",
                                    .default_label = "photos on server-a"}};
    const Place place_b{.section = Place::Section::network,
                        .label = "Share B",
                        .path = {},
                        .icon = "server",
                        .network = {.uri = "smb://server-b/docs",
                                    .scheme = "smb",
                                    .host = "server-b",
                                    .default_label = "docs on server-b"}};
    const Place place_c{.section = Place::Section::network,
                        .label = "Share C",
                        .path = {},
                        .icon = "server",
                        .network = {.uri = "sftp://server-c/srv",
                                    .scheme = "sftp",
                                    .host = "server-c",
                                    .default_label = "srv on server-c"}};
    browser.set_places({place_a, place_b, place_c});

    const auto now = Browser::Clock::now();
    const auto type_and_enter = [&](std::string_view pw) {
        for (const char ch : pw) {
            browser.key(make_key(XKB_KEY_a, std::string{ch}), now);
        }
        browser.key(make_key(XKB_KEY_Return), now);
    };

    // 1. Two shares connect at once; B asks while A owns the card. A's retry enters immediately
    // ahead of B, and each password goes only to its own server.
    browser.open_place(place_a);
    browser.open_place(place_b);
    REQUIRE(mounts.size() == 2);

    std::vector<std::string> a_passwords;
    std::vector<std::string> b_passwords;
    bool a_aborted = false;
    bool b_aborted = false;

    find_mount(place_a.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply& reply, bool aborted) {
                                   a_aborted = aborted;
                                   if (!aborted) {
                                       a_passwords.emplace_back(reply.password);
                                   }
                                   return true;
                               });
    REQUIRE(browser.network_auth_card().is_open());
    CHECK(browser.network_auth_card().title() == "Connect to “server-a”");

    // B's prompt must queue instead of replacing A's open card.
    find_mount(place_b.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply& reply, bool aborted) {
                                   b_aborted = aborted;
                                   if (!aborted) {
                                       b_passwords.emplace_back(reply.password);
                                   }
                                   return true;
                               });
    CHECK(browser.network_auth_card().is_open());
    CHECK(browser.network_auth_card().title() == "Connect to “server-a”");
    CHECK_FALSE(a_aborted);
    CHECK_FALSE(b_aborted);

    // User types A's first (wrong) password -> goes to A, never B.
    type_and_enter("pass-a-1");
    CHECK(a_passwords == std::vector<std::string>{"pass-a-1"});
    CHECK(b_passwords.empty());
    CHECK(browser.network_auth_card().is_busy());

    // A asks again (retry): enters immediately because A still owns the card.
    find_mount(place_a.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply& reply, bool aborted) {
                                   if (!aborted) {
                                       a_passwords.emplace_back(reply.password);
                                   }
                                   return true;
                               });
    CHECK(browser.network_auth_card().title() == "Connect to “server-a”");
    CHECK_FALSE(browser.network_auth_card().is_busy());
    CHECK_FALSE(browser.network_auth_card().problem().empty());

    // User types A's right password and A finishes -> card promotes B.
    type_and_enter("pass-a-2");
    CHECK(a_passwords == std::vector<std::string>{"pass-a-1", "pass-a-2"});
    CHECK(b_passwords.empty());
    find_mount(place_a.network.uri).done(share_a, {});

    REQUIRE(browser.network_auth_card().is_open());
    CHECK(browser.network_auth_card().title() == "Connect to “server-b”");
    CHECK(browser.network_auth_card().problem().empty());

    // User types B's password -> goes to B, B finishes, card closes.
    type_and_enter("pass-b");
    CHECK(b_passwords == std::vector<std::string>{"pass-b"});
    find_mount(place_b.network.uri).done(share_b, {});
    CHECK_FALSE(browser.network_auth_card().is_open());

    // 2. Cancelling a queued share removes its prompt with aborted=true and leaves the active card
    // untouched; cancelling the active share promotes the next queued share.
    mounts.clear();
    browser.open_place(place_a);
    browser.open_place(place_b);
    browser.open_place(place_c);
    REQUIRE(mounts.size() == 3);

    bool a2_aborted = false;
    bool b2_aborted = false;
    bool c2_aborted = false;
    std::string c2_password;

    find_mount(place_a.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply&, bool aborted) {
                                   a2_aborted = aborted;
                                   return true;
                               });
    find_mount(place_b.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply&, bool aborted) {
                                   b2_aborted = aborted;
                                   return true;
                               });
    find_mount(place_c.network.uri)
        .callbacks.on_password({.need_password = true},
                               [&](const NetworkAuthCard::PasswordReply& reply, bool aborted) {
                                   c2_aborted = aborted;
                                   if (!aborted) {
                                       c2_password = std::string{reply.password};
                                   }
                                   return true;
                               });

    CHECK(browser.network_auth_card().title() == "Connect to “server-a”");

    // Cancel queued B -> B's prompt aborted, A's card stays open.
    browser.cancel_network_connect(place_b.network.uri);
    CHECK(b2_aborted);
    CHECK(find_mount(place_b.network.uri).cancelled);
    CHECK_FALSE(a2_aborted);
    CHECK_FALSE(c2_aborted);
    CHECK(browser.network_auth_card().is_open());
    CHECK(browser.network_auth_card().title() == "Connect to “server-a”");

    // Cancel active A via Escape -> A aborted & cancelled, C promoted immediately.
    browser.key(make_key(XKB_KEY_Escape), now);
    CHECK(a2_aborted);
    CHECK(find_mount(place_a.network.uri).cancelled);
    REQUIRE(browser.network_auth_card().is_open());
    CHECK(browser.network_auth_card().title() == "Connect to “server-c”");

    type_and_enter("pass-c");
    CHECK(c2_password == "pass-c");
    find_mount(place_c.network.uri).done(share_c, {});
    CHECK_FALSE(browser.network_auth_card().is_open());
}

TEST_CASE("network places: a password pasted late never reaches another field or server") {
    const TempDir root;
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.open(root.path);

    std::vector<nordend::views::SystemClipboard::Done> reads;
    int offers = 0;
    browser.set_system_clipboard({
        .offer = [&](const auto&) { ++offers; },
        .clear = [] {},
        .owned = [] { return false; },
        .generation = [] { return std::uint64_t{1}; },
        .types = [] { return std::vector<std::string>{"text/plain;charset=utf-8"}; },
        .read =
            [&](const std::string&, nordend::views::SystemClipboard::Done done) {
                reads.push_back(std::move(done));
            },
    });

    std::vector<NetworkShares::MountCallbacks> asks;
    browser.set_network_shares({
        .mount = [&](std::string_view, NetworkShares::MountCallbacks callbacks,
                     const NetworkShares::Mounted&) -> NetworkShares::MountId {
            asks.push_back(std::move(callbacks));
            return asks.size();
        },
        .cancel_mount = [](NetworkShares::MountId) {},
        .unmount = [](const std::string&, const std::string&, const NetworkShares::Done&) {},
    });
    const auto place = [](std::string host) {
        Place made{.section = Place::Section::network, .label = host, .path = {}, .icon = "server"};
        made.network.uri = "smb://" + host + "/share";
        made.network.scheme = "smb";
        made.network.host = std::move(host);
        return made;
    };
    browser.set_places({place("one"), place("two")});
    browser.open_place(place("one"));
    browser.open_place(place("two"));
    REQUIRE(asks.size() == 2);

    std::vector<std::string> sent;
    const auto answer = [&](const NetworkAuthCard::PasswordReply& reply, bool aborted) {
        sent.push_back(aborted ? "aborted" : std::string{reply.password});
        return true;
    };
    asks[0].on_password({.need_username = true, .need_password = true}, answer);
    asks[1].on_password({.need_password = true}, answer);

    const auto now = Browser::Clock::now();
    const NetworkAuthCard& card = browser.network_auth_card();
    const auto control = [&](xkb_keysym_t keysym) {
        browser.key(make_key(keysym, {}, {.ctrl = true}), now);
    };
    const auto deliver = [&](std::string text) {
        REQUIRE(reads.size() == 1);
        const auto done = std::move(reads.front());
        reads.clear();
        done(std::move(text));
    };

    browser.key(make_key(XKB_KEY_Tab), now);
    REQUIRE(card.focus() == NetworkAuthCard::Focus::password);
    control(XKB_KEY_v);
    deliver("app-password");
    CHECK(card.typed() == 12);
    control(XKB_KEY_c);
    control(XKB_KEY_x);
    CHECK(offers == 0);
    CHECK(card.typed() == 12);

    // The username has the keyboard by the time the clipboard answers.
    control(XKB_KEY_v);
    browser.key(make_key(XKB_KEY_Tab), now);
    REQUIRE(card.focus() == NetworkAuthCard::Focus::username);
    deliver("late");
    CHECK(card.username().empty());
    CHECK(card.typed() == 12);

    // The other server has the card by then.
    browser.key(make_key(XKB_KEY_Tab), now);
    control(XKB_KEY_v);
    browser.key(make_key(XKB_KEY_Escape), now);
    REQUIRE(card.title() == "Connect to “two”");
    deliver("late");
    CHECK(card.typed() == 0);

    // Nothing is asked any more.
    control(XKB_KEY_v);
    browser.key(make_key(XKB_KEY_Escape), now);
    CHECK_FALSE(card.is_open());
    deliver("late");
    CHECK(sent == std::vector<std::string>{"aborted", "aborted"});
}

TEST_CASE("network addresses: typed ones, Nextcloud's, and those of folders on a mounted share") {
    using nordend::fs::is_network_address;
    using nordend::fs::network_address_of;
    using nordend::fs::network_place;
    const auto uri = [](std::string_view typed) {
        const auto place = network_place(typed);
        return place ? place->network.uri : std::string{"-"};
    };

    CHECK(is_network_address(" SFTP://me@host"));
    CHECK(is_network_address("nextcloud://"));
    CHECK_FALSE(is_network_address("https://example.com"));
    CHECK_FALSE(is_network_address("smb:/nas"));
    CHECK_FALSE(is_network_address("/home/smb://nas"));

    CHECK(uri(" smb://nas/My Files ") == "smb://nas/My%20Files");
    CHECK(uri("smb://nas/a%20b") == "smb://nas/a%20b");
    CHECK(uri("smb://me:secret@nas/x") == "smb://me@nas/x");
    CHECK(uri("smb://") == "-");
    CHECK(uri("smb://nas") == "-");
    CHECK(uri("smb://nas/") == "-");
    CHECK(uri("smb://nas/100%") == "-");
    CHECK(uri("sftp://nas:port/") == "-");

    CHECK(uri("nextcloud://anna@cloud.example.com") ==
          "davs://anna@cloud.example.com/remote.php/dav/files/anna/");
    CHECK(uri("Nextcloud://anna:pw@cloud.example.com:8443/nc/") ==
          "davs://anna@cloud.example.com:8443/nc/remote.php/dav/files/anna/");
    CHECK(uri("nextcloud://a b@cloud.example.com") ==
          "davs://a%20b@cloud.example.com/remote.php/dav/files/a%20b/");
    CHECK(uri("nextcloud://cloud.example.com") == "-");
    CHECK(uri("nextcloud://anna@") == "-");
    CHECK(network_place("smb://nas/photos/2024")->label == "2024 on nas");
    // A line break in a pasted address cannot add a line of its own to the bookmarks file.
    if (const auto pasted = network_place("smb://nas/photos\nfile:///etc")) {
        CHECK_FALSE(pasted->network.uri.contains('\n'));
    }
    CHECK(network_place("nextcloud://anna@cloud.example.com")->label ==
          "anna on cloud.example.com");

    const std::string mounts =
        "22 1 0:21 / / rw - ext4 /dev/root rw\n"
        "40 22 0:50 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n";
    const auto address = [&](std::string_view inside) {
        return network_address_of(mounts, fs::path{"/run/user/1000/gvfs"} / inside).value_or("-");
    };
    CHECK(address("smb-share:server=nas,share=my%20files,user=me/a b/c") ==
          "smb://me@nas/my%20files/a%20b/c");
    CHECK(address("smb-share:domain=WORK,server=nas,share=x,user=me") == "smb://WORK;me@nas/x");
    CHECK(address("smb-server:server=nas") == "smb://nas");
    CHECK(address("sftp:host=nas,port=2222,user=me/home/me") == "sftp://me@nas:2222/home/me");
    CHECK(address("sftp:host=fe80%3A%3A1/srv") == "sftp://[fe80::1]/srv");
    CHECK(address("dav:host=c.example,ssl=true,user=anna,"
                  "prefix=%2Fremote.php%2Fdav%2Ffiles%2Fanna/Photos") ==
          "davs://anna@c.example/remote.php/dav/files/anna/Photos");
    CHECK(address("dav:host=c.example,ssl=false") == "dav://c.example");
    CHECK(address("mtp:host=Phone/DCIM") == "-");
    CHECK(address("smb-share:server=nas,share=%00") == "-");
    CHECK(address("") == "-");
    CHECK_FALSE(network_address_of(mounts, "/home/me/smb-share:server=nas,share=x").has_value());
    // What is built can be read back.
    CHECK(uri(address("smb-share:server=nas,share=%C5%82%C3%B3d%C5%BA")) ==
          "smb://nas/%C5%82%C3%B3d%C5%BA");

    using nordend::fs::add_network_bookmark;
    CHECK(add_network_bookmark("file:///a A", "smb://nas/x") == "file:///a A\nsmb://nas/x\n");
    CHECK_FALSE(add_network_bookmark("smb://me:pw@NAS/x/ Files\n", "smb://me@nas/x"));
    CHECK_FALSE(add_network_bookmark("", "https://example.com"));
}

TEST_CASE("network places: an address typed in the header is connected, listed and bookmarked") {
    const TempDir root;
    const fs::path share = root.path / "share";
    const fs::path bookmarks = root.path / "bookmarks";
    fs::create_directories(share);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_bookmarks_file(bookmarks);
    browser.open(root.path);

    const Place disk{.section = Place::Section::drives, .label = "/", .path = "/", .icon = "disk"};
    bool mounted = false;
    // As the app gives the places: the file's, the typed ones, then what gvfs has mounted.
    const auto refresh = [&] {
        std::vector<Place> places =
            nordend::fs::parse_network_bookmarks(nordend::core::read_text_file(bookmarks).text);
        places.push_back(disk);
        places = browser.with_typed_shares(std::move(places));
        for (Place& place : places) {
            if (place.section == Place::Section::network && mounted) {
                place.network.mounted = true;
                place.network.mount_point = share;
                place.path = share;
            }
        }
        browser.set_places(std::move(places));
    };
    std::vector<std::string> asked;
    std::vector<NetworkShares::Mounted> answers;
    browser.set_network_shares({
        .mount = [&](std::string_view uri, const NetworkShares::MountCallbacks&,
                     NetworkShares::Mounted done) -> NetworkShares::MountId {
            asked.emplace_back(uri);
            answers.push_back(std::move(done));
            return asked.size();
        },
        .cancel_mount = [](NetworkShares::MountId) {},
        .unmount = [](const std::string&, const std::string&, const NetworkShares::Done&) {},
        .refresh = refresh,
    });
    browser.set_places_reload(refresh);
    refresh();
    const auto shares = [&] {
        std::vector<Place> found = browser.sidebar().places();
        std::erase_if(found, [](const Place& p) { return p.section != Place::Section::network; });
        return found;
    };

    CHECK_FALSE(browser.open_address("nextcloud://cloud.example.com"));
    CHECK_FALSE(browser.open_address("smb://nas"));
    CHECK(browser.status_bar().message().find("smb://server/share") != std::string::npos);
    CHECK(asked.empty());
    CHECK(shares().empty());

    // A failed or cancelled connection leaves nothing behind.
    REQUIRE(browser.open_address("smb://me:secret@nas/x"));
    CHECK(asked == std::vector<std::string>{"smb://me@nas/x"});
    REQUIRE(shares().size() == 1);
    CHECK(shares().front().network.connecting);
    answers.back()({}, {.kind = NetworkShares::ErrorKind::timeout});
    CHECK(shares().empty());
    REQUIRE(browser.open_address("smb://me@nas/x"));
    browser.cancel_network_connect("smb://me@nas/x");
    CHECK(shares().empty());

    REQUIRE(browser.open_address("smb://me@nas/x"));
    mounted = true;
    refresh();
    answers.back()(share, {});
    CHECK(browser.columns().column(browser.columns().column_count() - 1).folder().base() == share);
    REQUIRE(shares().size() == 1);
    CHECK_FALSE(shares().front().network.bookmarked);
    CHECK(browser.sidebar().places().back().section == Place::Section::drives);
    CHECK_FALSE(fs::exists(bookmarks));

    // The share's folder is bookmarked by its address, once.
    browser.add_to_sidebar({share});
    REQUIRE(
        run_until(loop, [&] { return !shares().empty() && shares().front().network.bookmarked; }));
    CHECK(nordend::core::read_text_file(bookmarks).text == "smb://me@nas/x\n");
    CHECK(shares().size() == 1);
    browser.add_to_sidebar({share});
    CHECK(browser.status_bar().message().contains("Already in the sidebar"));

    // Not bookmarked any more, it stays while connected and goes with the connection.
    browser.remove_network_from_sidebar("smb://me@nas/x");
    REQUIRE(
        run_until(loop, [&] { return !shares().empty() && !shares().front().network.bookmarked; }));
    mounted = false;
    refresh();
    CHECK(shares().empty());
    refresh();
    CHECK(shares().empty());
}

TEST_CASE("a one-time code asked after the password is not a failed sign-in") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    fs::create_directories(gvfs_root);
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_network_shares(make_network_shares(lazy));
    browser.open(root.path);
    const Place share{
        .section = Place::Section::network,
        .label = "Srv",
        .path = {},
        .icon = "server",
        .network = {
            .uri = "sftp://me@srv/", .scheme = "sftp", .host = "srv", .default_label = "srv"}};
    browser.set_places({share});
    bool code_asked = false;
    daemon.on_mount = [&](MiniGvfsd::MountCall call) {
        daemon.ask_password(
            call, "Enter password for me on srv", "me", "",
            static_cast<std::uint32_t>(GvfsPasswordFlags::need_password |
                                       GvfsPasswordFlags::saving_supported),
            [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>&) {
                code_asked = true;
                daemon.ask_password(
                    call, "Enter verification code for me on srv", "me", "",
                    static_cast<std::uint32_t>(GvfsPasswordFlags::need_password |
                                               GvfsPasswordFlags::saving_supported),
                    [](const std::expected<dbus::ReceivedMessage, dbus::CallError>&) {});
            });
    };
    browser.open_place(share);
    REQUIRE(run_until(loop, [&] { return browser.network_auth_card().is_open(); }));
    CHECK(browser.network_auth_card().title() == "Connect to “srv”");
    CHECK(browser.network_auth_card().message() == "Enter password for me on srv");
    const auto now = Browser::Clock::now();
    browser.key(make_key(XKB_KEY_a, "x"), now);
    // Tick Remember password before submitting the first prompt.
    browser.key(make_key(XKB_KEY_Tab), now);
    browser.key(make_key(XKB_KEY_space, " "), now);
    CHECK(browser.network_auth_card().remember());
    browser.key(make_key(XKB_KEY_Return), now);
    REQUIRE(run_until(loop, [&] {
        return code_asked && browser.network_auth_card().is_open() &&
               !browser.network_auth_card().is_busy();
    }));
    CHECK(browser.network_auth_card().title() == "Connect to “srv”");
    CHECK(browser.network_auth_card().message() == "Enter verification code for me on srv");
    CHECK(browser.network_auth_card().problem().empty());
    CHECK(browser.network_auth_card().typed() == 0);
    CHECK_FALSE(browser.network_auth_card().remember());
}

TEST_CASE(
    "network places: proxy prompt shows gvfs text, resets remember, and retries only on "
    "same prompt") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    fs::create_directories(gvfs_root);
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_network_shares(make_network_shares(lazy));
    browser.open(root.path);
    const Place share{.section = Place::Section::network,
                      .label = "Cloud",
                      .path = {},
                      .icon = "server",
                      .network = {.uri = "davs://cloud.example/dav",
                                  .scheme = "davs",
                                  .host = "cloud.example",
                                  .default_label = "dav on cloud.example"}};
    browser.set_places({share});
    int stage = 0;
    daemon.on_mount = [&](MiniGvfsd::MountCall call) {
        daemon.ask_password(
            call, "Authentication Required\nEnter password for “WebDAV share”:", "alice", "",
            static_cast<std::uint32_t>(GvfsPasswordFlags::need_username |
                                       GvfsPasswordFlags::need_password |
                                       GvfsPasswordFlags::saving_supported),
            [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>&) {
                stage = 1;
                daemon.ask_password(
                    call, "Authentication Required\nEnter proxy password:", "", "",
                    static_cast<std::uint32_t>(GvfsPasswordFlags::need_password |
                                               GvfsPasswordFlags::saving_supported),
                    [&, call](const std::expected<dbus::ReceivedMessage, dbus::CallError>&) {
                        stage = 2;
                        daemon.ask_password(
                            call, "Authentication Required\nEnter proxy password:", "", "",
                            static_cast<std::uint32_t>(GvfsPasswordFlags::need_password |
                                                       GvfsPasswordFlags::saving_supported),
                            [](const std::expected<dbus::ReceivedMessage, dbus::CallError>&) {});
                    });
            });
    };
    browser.open_place(share);
    REQUIRE(run_until(loop, [&] { return browser.network_auth_card().is_open(); }));
    const auto now = Browser::Clock::now();
    browser.key(make_key(XKB_KEY_a, "s"), now);
    browser.key(make_key(XKB_KEY_Tab), now);
    browser.key(make_key(XKB_KEY_space, " "), now);
    CHECK(browser.network_auth_card().remember());
    browser.key(make_key(XKB_KEY_Return), now);

    // Different prompt (proxy password): no Authentication failed, empty password, Remember off.
    REQUIRE(run_until(loop, [&] {
        return stage == 1 && browser.network_auth_card().is_open() &&
               !browser.network_auth_card().is_busy();
    }));
    CHECK(browser.network_auth_card().title() == "Connect to “cloud.example”");
    CHECK(browser.network_auth_card().message() ==
          "Authentication Required\nEnter proxy password:");
    CHECK(browser.network_auth_card().problem().empty());
    CHECK(browser.network_auth_card().typed() == 0);
    CHECK_FALSE(browser.network_auth_card().remember());

    // Same proxy prompt repeated: Authentication failed is shown.
    browser.key(make_key(XKB_KEY_a, "p"), now);
    browser.key(make_key(XKB_KEY_Return), now);
    REQUIRE(run_until(loop, [&] {
        return stage == 2 && browser.network_auth_card().is_open() &&
               !browser.network_auth_card().is_busy();
    }));
    CHECK_FALSE(browser.network_auth_card().problem().empty());
    CHECK(browser.network_auth_card().typed() == 0);
}

TEST_CASE("a mounted share's bookmark removed leaves its open folder alone") {
    const TempDir root;
    const fs::path share_dir = root.path / "gvfs" / "smb-share:server=nas,share=photos";
    fs::create_directories(share_dir);
    std::ofstream{share_dir / "pic.jpg"} << "data";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.open(root.path);
    browser.set_mode(Browser::Mode::grid);
    browser.set_places({{.section = Place::Section::network,
                         .label = "Photos",
                         .path = share_dir,
                         .icon = "server",
                         .network = {.uri = "smb://nas/photos",
                                     .scheme = "smb",
                                     .host = "nas",
                                     .default_label = "photos on nas",
                                     .mount_point = share_dir,
                                     .mounted = true}}});
    browser.open(share_dir);
    REQUIRE(run_until(
        loop, [&] { return !browser.loading() && browser.grid().folder()->path() == share_dir; }));
    browser.set_places({});  // the bookmark is gone, the mount is not
    CAPTURE(browser.grid().folder()->model().problem());
    CHECK_FALSE(static_cast<bool>(browser.grid().folder()->model().error()));
}

TEST_CASE("network places: removing a mounted bookmark keeps its folder open until gvfs unmounts") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    const fs::path share_dir = gvfs_root / "smb-share:server=nas,share=photos";
    const fs::path home_dir = root.path / "home";
    fs::create_directories(share_dir);
    fs::create_directories(home_dir);
    std::ofstream{share_dir / "pic.jpg"} << "data";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    const WireMount mounted{.dbus_id = daemon.unique_name(),
                            .object_path = "/org/gtk/vfs/mount/1",
                            .display_name = "photos on nas",
                            .stable_name = "smb-share:server=nas,share=photos",
                            .fuse_mountpoint = share_dir.string(),
                            .spec = smb_spec("nas", "photos", "alice")};
    daemon.mounts = {mounted};

    std::vector<Place> base_places = {
        {.section = Place::Section::places,
         .label = "Home",
         .path = home_dir,
         .icon = "home",
         .key = "home"},
        {.section = Place::Section::network,
         .label = "Photos",
         .path = {},
         .icon = "server",
         .network = {.uri = "smb://nas/photos",
                     .scheme = "smb",
                     .host = "nas",
                     .default_label = "photos on nas"}},
    };
    std::function<void()> refresh_places;
    LazyGvfs lazy{loop,
                  [&] {
                      if (refresh_places) {
                          refresh_places();
                      }
                  },
                  bus_addr, gvfs_root};
    // Destroyed before lazy, which the shares it holds refer to.
    std::unique_ptr<Browser> browser;
    browser = std::make_unique<Browser>(
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {});
    browser->set_network_shares(make_network_shares(lazy));
    refresh_places = [&] { browser->set_places(lazy.apply(base_places)); };
    browser->open(home_dir);
    browser->set_mode(Browser::Mode::grid);
    refresh_places();
    REQUIRE(run_until(loop, [&] { return browser->sidebar().places().at(1).network.mounted; }));

    browser->open(share_dir);
    REQUIRE(run_until(loop, [&] {
        return !browser->loading() && browser->grid().folder()->path() == share_dir;
    }));

    // Removing the bookmark does not disconnect the open folder while gvfs still holds the mount.
    base_places.pop_back();
    refresh_places();
    CHECK_FALSE(static_cast<bool>(browser->grid().folder()->model().error()));

    // A real Unmounted signal from gvfs still marks the open folder disconnected with its label.
    daemon.mounts.clear();
    daemon.emit_signal("Unmounted", mounted);
    REQUIRE(run_until(
        loop, [&] { return static_cast<bool>(browser->grid().folder()->model().error()); }));
    CHECK(browser->grid().folder()->model().problem().find("Photos") != std::string::npos);
}

TEST_CASE("network places: smb://server bookmark without share is refused immediately") {
    const TempDir root;
    const fs::path sock = root.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const fs::path gvfs_root = root.path / "gvfs";
    fs::create_directories(gvfs_root);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    MiniGvfsd daemon{loop, bus_addr};
    LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_network_shares(make_network_shares(lazy));
    browser.open(root.path);

    const std::vector<Place> bookmarks = nordend::fs::parse_network_bookmarks("smb://nas NAS\n");
    REQUIRE(bookmarks.size() == 1);
    browser.set_places(bookmarks);

    browser.open_place(bookmarks.front());
    CHECK(daemon.mount_calls == 0);
    CHECK(browser.status_bar().message().find("smb://server/share") != std::string::npos);
}
