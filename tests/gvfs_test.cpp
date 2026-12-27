#include "nordend/platform/gvfs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "network_shares.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/secret.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/share_session.hpp"
#include "nordend/views/browser.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
using nordend::core::EventLoop;
using nordend::core::Secret;
using nordend::platform::DbusLoop;
using nordend::platform::Gvfs;
using nordend::platform::GvfsChoiceReply;
using nordend::platform::GvfsError;
using nordend::platform::GvfsErrorKind;
using nordend::platform::GvfsMount;
using nordend::platform::GvfsMountResult;
using nordend::platform::GvfsMountSpec;
using nordend::platform::GvfsPasswordFlags;
using nordend::platform::GvfsPasswordPrompt;
using nordend::platform::GvfsPasswordReply;
using nordend::platform::GvfsPasswordSave;
using nordend::platform::GvfsProcessesPrompt;
using nordend::platform::GvfsQuestionPrompt;
using nordend::platform::parse_gvfs_ask_password;
using nordend::platform::parse_gvfs_ask_question;
using nordend::platform::parse_gvfs_mount_signal;
using nordend::platform::parse_gvfs_mounts;
using nordend::platform::parse_gvfs_show_processes;
using nordend::platform::parse_gvfs_uri;
using nordend::platform::ParsedGvfsMountSignal;
using nordend::platform::ParsedGvfsUri;
using nordend::platform::validate_gvfs_fuse_path;
using nordend::platform::write_gvfs_mount_spec;
using nordend::test::PrivateBus;
using nordend::test::TempDir;

namespace {

std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    REQUIRE(in.good());
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

constexpr std::string_view kGvfsDaemonName = "org.gtk.vfs.Daemon";
constexpr std::string_view kGvfsDaemonPath = "/org/gtk/vfs/Daemon";
constexpr std::string_view kMountTrackerPath = "/org/gtk/vfs/mounttracker";
constexpr std::string_view kMountTrackerIface = "org.gtk.vfs.MountTracker";
constexpr std::string_view kMountIface = "org.gtk.vfs.Mount";
constexpr std::string_view kMountOpIface = "org.gtk.vfs.MountOperation";
constexpr std::string_view kProgressIface = "org.gtk.vfs.Progress";

constexpr std::string_view kGioExists =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code2";
constexpr std::string_view kGioNoSpace =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code12";
constexpr std::string_view kGioPermissionDenied =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code14";
constexpr std::string_view kGioNotSupported =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code15";
constexpr std::string_view kGioNotMounted =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code16";
constexpr std::string_view kGioAlreadyMounted =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code17";
constexpr std::string_view kGioBusy =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code26";
constexpr std::string_view kGioHostNotFound =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code28";
constexpr std::string_view kGioFailedHandled =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code30";

bool run_loop_until(EventLoop& loop, const std::function<bool()>& done,
                    std::chrono::milliseconds limit = 5000ms) {
    if (done()) {
        return true;
    }
    const auto poll_id = loop.add_timer(5ms, 5ms, [&] {
        if (done()) {
            loop.quit();
        }
    });
    const auto stop_id = loop.add_timer(limit, 0ms, [&] { loop.quit(); });
    loop.run();
    loop.remove(poll_id);
    loop.remove(stop_id);
    return done();
}

void run_loop_for(EventLoop& loop, std::chrono::milliseconds duration) {
    const auto stop_id = loop.add_timer(duration, 0ms, [&] { loop.quit(); });
    loop.run();
    loop.remove(stop_id);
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

void write_spec_raw(dbus::Writer& w, const GvfsMountSpec& spec) {
    REQUIRE(w.open_struct().has_value());
    const std::vector<std::byte> prefix =
        nul_bytes(spec.mount_prefix.empty() ? std::string_view{"/"} : spec.mount_prefix);
    REQUIRE(w.bytes(prefix).has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    for (const auto& [key, val] : spec.items) {
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(key).has_value());
        REQUIRE(w.open_variant("ay").has_value());
        const std::vector<std::byte> raw = nul_bytes(val);
        REQUIRE(w.bytes(raw).has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

struct WireMountEntry {
    std::string dbus_id{":1.99"};
    std::string object_path{"/org/gtk/vfs/mount/1"};
    std::string display_name{"share on nas"};
    std::string stable_name{"smb-share:server=nas,share=media"};
    std::string x_content_types;
    std::string icon{"folder-remote"};
    std::string symbolic_icon{"folder-remote-symbolic"};
    std::string encoding{"utf-8"};
    bool user_visible{true};
    std::string fuse_mountpoint;
    GvfsMountSpec spec;
    std::string default_location{"/"};
};

void write_mount_entry(dbus::Writer& w, const WireMountEntry& entry) {
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.string(entry.dbus_id).has_value());
    REQUIRE(w.object_path(entry.object_path).has_value());
    REQUIRE(w.string(entry.display_name).has_value());
    REQUIRE(w.string(entry.stable_name).has_value());
    REQUIRE(w.string(entry.x_content_types).has_value());
    REQUIRE(w.string(entry.icon).has_value());
    REQUIRE(w.string(entry.symbolic_icon).has_value());
    REQUIRE(w.string(entry.encoding).has_value());
    REQUIRE(w.boolean(entry.user_visible).has_value());
    const std::vector<std::byte> fuse = nul_bytes(entry.fuse_mountpoint);
    REQUIRE(w.bytes(fuse).has_value());
    write_spec_raw(w, entry.spec);
    const std::vector<std::byte> def_loc = nul_bytes(entry.default_location);
    REQUIRE(w.bytes(def_loc).has_value());
    REQUIRE(w.close().has_value());
}

GvfsMountSpec make_smb_spec(std::string_view server, std::string_view share,
                            std::string_view user = {}) {
    GvfsMountSpec spec;
    spec.mount_prefix = "/";
    spec.items.emplace_back("server", std::string{server});
    spec.items.emplace_back("share", std::string{share});
    spec.items.emplace_back("type", "smb-share");
    if (!user.empty()) {
        spec.items.emplace_back("user", std::string{user});
    }
    std::ranges::sort(spec.items, {}, &std::pair<std::string, std::string>::first);
    return spec;
}

GvfsMountSpec make_dav_spec(std::string_view host, bool ssl, std::string_view prefix) {
    GvfsMountSpec spec;
    spec.mount_prefix = std::string{prefix};
    spec.items.emplace_back("host", std::string{host});
    spec.items.emplace_back("ssl", ssl ? "true" : "false");
    spec.items.emplace_back("type", "dav");
    std::ranges::sort(spec.items, {}, &std::pair<std::string, std::string>::first);
    return spec;
}

std::string bytes_to_text(std::span<const std::byte> bytes) {
    const auto nul = std::ranges::find(bytes, std::byte{0});
    const auto len = static_cast<std::size_t>(nul - bytes.begin());
    std::string out(len, '\0');
    if (len > 0) {
        std::memcpy(out.data(), bytes.data(), len);
    }
    return out;
}

GvfsMountSpec read_spec_raw(dbus::Reader& reader) {
    GvfsMountSpec spec;
    REQUIRE(reader.enter_struct().has_value());
    const auto prefix = reader.bytes();
    REQUIRE(prefix.has_value());
    spec.mount_prefix = bytes_to_text(*prefix);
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
        spec.items.emplace_back(std::string{*key}, bytes_to_text(*val));
        REQUIRE(reader.leave().has_value());
        REQUIRE(reader.leave().has_value());
    }
    REQUIRE(reader.leave().has_value());
    REQUIRE(reader.leave().has_value());
    std::ranges::sort(spec.items, {}, &std::pair<std::string, std::string>::first);
    return spec;
}

struct PushCall {
    std::uint32_t serial{0};
    std::string sender;
    std::string object_path;
    std::string remote_path;
    std::string local_path;
    bool remote_nul_terminated{false};
    bool local_nul_terminated{false};
    bool send_progress{false};
    std::uint32_t flags{0};
    std::string progress_obj_path;
    bool remove_source{false};
};

// Separate D-Bus connection impersonating a gvfs backend (owning org.gtk.vfs.mountpoint_*)
// that asks MountOperation prompts and handles org.gtk.vfs.Mount.Unmount, Push, and Daemon.Cancel.
struct FakeGvfsBackend {
    std::unique_ptr<dbus::Connection> conn;
    std::unique_ptr<DbusLoop> bus;
    std::string mount_object_path{"/org/gtk/vfs/mount/1"};

    int unmount_calls{0};
    std::vector<std::string> unmounted_paths;
    std::string last_unmount_dbus_id;
    std::string last_unmount_obj_path;
    std::uint32_t last_unmount_flags{99};
    bool hang_unmount{false};
    std::string unmount_error_name;
    int unmount_errors_left{-1};  // -1: every call fails
    std::string unmount_error_message;
    std::function<void(PushCall)> on_push;
    std::vector<std::uint32_t> cancelled_serials;

    FakeGvfsBackend(EventLoop& loop, const dbus::Address& addr,
                    std::string_view well_known_name = "org.gtk.vfs.mountpoint_4242") {
        auto c = dbus::Connection::connect(addr);
        REQUIRE(c.has_value());
        conn = std::move(*c);
        const auto deadline = dbus::Connection::Clock::now() + 5s;
        REQUIRE(dbus::run_until(*conn, [&] { return conn->ready(); }, deadline));
        if (!well_known_name.empty()) {
            const auto rep =
                dbus::request_name(*conn, well_known_name, dbus::kRequestNameDoNotQueue, deadline);
            REQUIRE(rep.has_value());
            REQUIRE(dbus::is_name_acquired(*rep));
        }
        conn->set_method_call_handler(
            [this](dbus::ReceivedMessage msg) { on_call(std::move(msg)); });
        bus = std::make_unique<DbusLoop>(loop, *conn, "fake-gvfs-backend");
    }

    ~FakeGvfsBackend() {
        bus.reset();
        conn.reset();
    }

    FakeGvfsBackend(const FakeGvfsBackend&) = delete;
    FakeGvfsBackend& operator=(const FakeGvfsBackend&) = delete;

    [[nodiscard]] std::string unique_name() const { return std::string{conn->unique_name()}; }

    void send_ask_password(std::string_view dest, std::string_view op_path, std::string_view prompt,
                           std::string_view default_user, std::string_view default_domain,
                           std::uint32_t flags, dbus::Connection::CallCallback on_reply) const {
        dbus::Writer body;
        REQUIRE(body.string(prompt).has_value());
        REQUIRE(body.string(default_user).has_value());
        REQUIRE(body.string(default_domain).has_value());
        REQUIRE(body.uint32(flags).has_value());
        const dbus::CallParams params{
            .destination = dest,
            .path = op_path,
            .interface = kMountOpIface,
            .member = "AskPassword",
        };
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

    void send_ask_question(std::string_view dest, std::string_view op_path, std::string_view prompt,
                           const std::vector<std::string>& choices,
                           dbus::Connection::CallCallback on_reply) const {
        dbus::Writer body;
        REQUIRE(body.string(prompt).has_value());
        REQUIRE(body.open_array("s").has_value());
        for (const std::string& choice : choices) {
            REQUIRE(body.string(choice).has_value());
        }
        REQUIRE(body.close().has_value());
        const dbus::CallParams params{
            .destination = dest,
            .path = op_path,
            .interface = kMountOpIface,
            .member = "AskQuestion",
        };
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

    void send_show_processes(std::string_view dest, std::string_view op_path,
                             std::string_view prompt, const std::vector<std::string>& choices,
                             const std::vector<std::int32_t>& pids,
                             dbus::Connection::CallCallback on_reply) const {
        dbus::Writer body;
        REQUIRE(body.string(prompt).has_value());
        REQUIRE(body.open_array("s").has_value());
        for (const std::string& choice : choices) {
            REQUIRE(body.string(choice).has_value());
        }
        REQUIRE(body.close().has_value());
        REQUIRE(body.open_array("i").has_value());
        for (const std::int32_t pid : pids) {
            REQUIRE(body.int32(pid).has_value());
        }
        REQUIRE(body.close().has_value());
        const dbus::CallParams params{
            .destination = dest,
            .path = op_path,
            .interface = kMountOpIface,
            .member = "ShowProcesses",
        };
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

    void send_aborted(std::string_view dest, std::string_view op_path,
                      dbus::Connection::CallCallback on_reply) const {
        const dbus::CallParams params{
            .destination = dest,
            .path = op_path,
            .interface = kMountOpIface,
            .member = "Aborted",
        };
        REQUIRE(conn->call(params, std::move(on_reply)).has_value());
        bus->sync();
    }

    void send_progress(std::string_view dest, std::string_view progress_path, std::uint64_t current,
                       std::uint64_t total, dbus::Connection::CallCallback on_reply = {}) const {
        dbus::Writer body;
        REQUIRE(body.uint64(current).has_value());
        REQUIRE(body.uint64(total).has_value());
        const dbus::CallParams params{
            .destination = dest,
            .path = progress_path,
            .interface = kProgressIface,
            .member = "Progress",
        };
        REQUIRE(conn->call(params, body, std::move(on_reply)).has_value());
        bus->sync();
    }

    void reply_push_ok(const PushCall& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void reply_push_error(const PushCall& call, std::string_view error_name,
                          std::string_view message) const {
        dbus::Writer body;
        REQUIRE(body.string(message).has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        hdr.error_name = error_name;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    static std::filesystem::path write_pushed_file(const PushCall& call,
                                                   const std::filesystem::path& mount_root,
                                                   std::string_view override_content = {},
                                                   bool use_override = false) {
        std::string_view rel{call.remote_path};
        while (rel.starts_with('/')) {
            rel.remove_prefix(1);
        }
        const std::filesystem::path dest = mount_root / rel;
        std::filesystem::create_directories(dest.parent_path());
        std::string data;
        if (use_override) {
            data.assign(override_content);
        } else {
            data = read_file_bytes(call.local_path);
        }
        std::ofstream out{dest, std::ios::binary | std::ios::trunc};
        REQUIRE(out.good());
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        REQUIRE(out.good());
        return dest;
    }

private:
    void on_call(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if (h.interface == kGvfsDaemonName && h.path == kGvfsDaemonPath && h.member == "Cancel") {
            dbus::Reader reader = msg.reader();
            const auto serial = reader.uint32();
            REQUIRE(serial.has_value());
            REQUIRE(reader.finish().has_value());
            cancelled_serials.push_back(*serial);
            if ((h.flags & dbus::kNoReplyExpected) == 0U) {
                dbus::Header hdr{};
                hdr.type = dbus::MessageType::method_return;
                hdr.reply_serial = h.serial;
                hdr.destination = h.sender;
                REQUIRE(conn->send(hdr).has_value());
                bus->sync();
            }
            return;
        }
        if (h.interface == kMountIface && h.member == "Push") {
            dbus::Reader reader = msg.reader();
            const auto remote = reader.bytes();
            const auto local = reader.bytes();
            const auto send_prog = reader.boolean();
            const auto flags = reader.uint32();
            const auto prog_path = reader.object_path();
            const auto remove_src = reader.boolean();
            REQUIRE(remote.has_value());
            REQUIRE(local.has_value());
            REQUIRE(send_prog.has_value());
            REQUIRE(flags.has_value());
            REQUIRE(prog_path.has_value());
            REQUIRE(remove_src.has_value());
            REQUIRE(reader.finish().has_value());

            PushCall call;
            call.serial = h.serial;
            call.sender = std::string{h.sender};
            call.object_path = std::string{h.path};
            call.remote_nul_terminated = !remote->empty() && remote->back() == std::byte{0};
            call.local_nul_terminated = !local->empty() && local->back() == std::byte{0};
            call.remote_path = bytes_to_text(*remote);
            call.local_path = bytes_to_text(*local);
            call.send_progress = *send_prog;
            call.flags = *flags;
            call.progress_obj_path = std::string{*prog_path};
            call.remove_source = *remove_src;
            if (on_push) {
                on_push(std::move(call));
            } else {
                reply_push_error(call, kGioNotSupported, "Operation not supported");
            }
            return;
        }
        if (h.interface == kMountIface && h.member == "Unmount") {
            ++unmount_calls;
            unmounted_paths.emplace_back(h.path);
            dbus::Reader reader = msg.reader();
            const auto id = reader.string();
            const auto obj = reader.object_path();
            const auto flags = reader.uint32();
            REQUIRE(id.has_value());
            REQUIRE(obj.has_value());
            REQUIRE(flags.has_value());
            REQUIRE(reader.finish().has_value());
            last_unmount_dbus_id.assign(*id);
            last_unmount_obj_path.assign(*obj);
            last_unmount_flags = *flags;

            if (hang_unmount) {
                return;
            }
            if (!unmount_error_name.empty() && unmount_errors_left != 0) {
                --unmount_errors_left;
                dbus::Writer body;
                REQUIRE(body.string(unmount_error_message).has_value());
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
            return;
        }
        dbus::Writer body;
        REQUIRE(body.string("unexpected backend call").has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = h.serial;
        hdr.destination = h.sender;
        hdr.error_name = "org.freedesktop.DBus.Error.UnknownMethod";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }
};

struct MountLocationCall {
    std::uint32_t serial{0};
    std::string sender;
    std::uint8_t flags{0};
    GvfsMountSpec spec;
    std::string source_dbus_id;
    std::string source_obj_path;
    std::vector<std::byte> raw_bytes;
};

// Fake org.gtk.vfs.Daemon on a private dbus-daemon.
struct FakeGvfsDaemon {
    std::unique_ptr<dbus::Connection> conn;
    std::unique_ptr<DbusLoop> bus;
    std::vector<WireMountEntry> mounts;

    int list_mounts_calls{0};
    bool fail_list_mounts{false};
    bool last_list_no_auto_start{false};
    bool last_list_user_visible_only{false};
    std::function<void(MountLocationCall)> on_mount_location;

    FakeGvfsDaemon(EventLoop& loop, const dbus::Address& addr) {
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
            [this](dbus::ReceivedMessage msg) { on_call(std::move(msg)); });
        bus = std::make_unique<DbusLoop>(loop, *conn, "fake-gvfsd");
    }

    ~FakeGvfsDaemon() { disconnect(); }

    FakeGvfsDaemon(const FakeGvfsDaemon&) = delete;
    FakeGvfsDaemon& operator=(const FakeGvfsDaemon&) = delete;

    void disconnect() {
        bus.reset();
        if (conn) {
            conn->close();
            conn.reset();
        }
    }

    void reply_mount_ok(const MountLocationCall& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void reply_mount_error(const MountLocationCall& call, std::string_view error_name,
                           std::string_view message) const {
        dbus::Writer body;
        REQUIRE(body.string(message).has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        hdr.error_name = error_name;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_mounted(const WireMountEntry& entry) {
        mounts.push_back(entry);
        dbus::Writer body;
        write_mount_entry(body, entry);
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kMountTrackerPath;
        hdr.interface = kMountTrackerIface;
        hdr.member = "Mounted";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_unmounted(const WireMountEntry& entry) {
        std::erase_if(mounts, [&](const WireMountEntry& item) {
            return item.dbus_id == entry.dbus_id && item.object_path == entry.object_path;
        });
        dbus::Writer body;
        write_mount_entry(body, entry);
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kMountTrackerPath;
        hdr.interface = kMountTrackerIface;
        hdr.member = "Unmounted";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

private:
    void on_call(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if (h.path == kMountTrackerPath && h.interface == kMountTrackerIface &&
            h.member == "ListMounts2") {
            ++list_mounts_calls;
            last_list_no_auto_start = (h.flags & dbus::kNoAutoStart) != 0;
            dbus::Reader reader = msg.reader();
            const auto vis = reader.boolean();
            REQUIRE(vis.has_value());
            REQUIRE(reader.finish().has_value());
            last_list_user_visible_only = *vis;

            if (fail_list_mounts) {
                dbus::Writer body;
                REQUIRE(body.string("ListMounts2 unavailable").has_value());
                dbus::Header hdr{};
                hdr.type = dbus::MessageType::error;
                hdr.reply_serial = h.serial;
                hdr.destination = h.sender;
                hdr.error_name = "org.freedesktop.DBus.Error.Failed";
                REQUIRE(conn->send(hdr, body).has_value());
                bus->sync();
                return;
            }

            dbus::Writer body;
            REQUIRE(body.open_array("(sossssssbay(aya{sv})ay)").has_value());
            for (const WireMountEntry& entry : mounts) {
                if (!*vis || entry.user_visible) {
                    write_mount_entry(body, entry);
                }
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
        if (h.path == kMountTrackerPath && h.interface == kMountTrackerIface &&
            h.member == "MountLocation") {
            dbus::Reader reader = msg.reader();
            MountLocationCall call;
            call.serial = h.serial;
            call.sender = std::string{h.sender};
            call.flags = h.flags;
            call.spec = read_spec_raw(reader);
            REQUIRE(reader.enter_struct().has_value());
            const auto src_id = reader.string();
            const auto src_path = reader.object_path();
            REQUIRE(src_id.has_value());
            REQUIRE(src_path.has_value());
            call.source_dbus_id.assign(*src_id);
            call.source_obj_path.assign(*src_path);
            REQUIRE(reader.leave().has_value());
            REQUIRE(reader.finish().has_value());
            call.raw_bytes = msg.bytes;
            if (on_mount_location) {
                on_mount_location(std::move(call));
            } else {
                reply_mount_error(call, kGioNotMounted, "no handler");
            }
            return;
        }
        dbus::Writer body;
        REQUIRE(body.string("unexpected daemon call").has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = h.serial;
        hdr.destination = h.sender;
        hdr.error_name = "org.freedesktop.DBus.Error.UnknownMethod";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }
};

}  // namespace

TEST_CASE("parse_gvfs_uri maps supported schemes according to gvfs") {
    struct Row {
        const char* uri;
        const char* scheme;
        const char* type;
        const char* host_key;
        const char* host_val;
        const char* share;
        const char* user;
        const char* domain;
        const char* port;
        const char* ssl;
        const char* mount_prefix;
        const char* path;
        bool had_password;
    };

    const std::array<Row, 20> rows{{
        {"smb://NAS.Local/Media/Photos/2026", "smb", "smb-share", "server", "nas.local", "media",
         "", "", "", "", "/", "/Photos/2026", false},
        {"smb://NAS.Local:445/Share/", "smb", "smb-share", "server", "nas.local", "share", "", "",
         "", "", "/", "/", false},
        {"smb://nas:4445/Share", "smb", "smb-share", "server", "nas", "share", "", "", "4445", "",
         "/", "/", false},
        {"smb://WORKGROUP;Alice@NAS/Docs/sub", "smb", "smb-share", "server", "nas", "docs", "Alice",
         "WORKGROUP", "", "", "/", "/sub", false},
        {"smb://;Bob@NAS/Docs", "smb", "smb-share", "server", "nas", "docs", "Bob", "", "", "", "/",
         "/", false},
        {"smb://[2001:DB8::1]/Share/file", "smb", "smb-share", "server", "[2001:db8::1]", "share",
         "", "", "", "", "/", "/file", false},
        {"smb://NAS/ŁÓDŹ/Pliki", "smb", "smb-share", "server", "nas", "łódź", "", "", "", "", "/",
         "/Pliki", false},
        {"smb://nas/%C5%81%C3%93D%C5%B9", "smb", "smb-share", "server", "nas", "łódź", "", "", "",
         "", "/", "/", false},
        {"smb://ŁÓDŹ-SRV/ŻÓŁĆ", "smb", "smb-share", "server", "łódź-srv", "żółć", "", "", "", "",
         "/", "/", false},
        {"smb://nas/A%FFZ", "smb", "smb-share", "server", "nas",
         "a\xFF"
         "z",
         "", "", "", "", "/", "/", false},
        {"sftp://Alice@Host.Example:22/home/alice", "sftp", "sftp", "host", "host.example", "",
         "Alice", "", "", "", "/", "/home/alice", false},
        {"ssh://Host.Example:2222/var/log", "ssh", "sftp", "host", "host.example", "", "", "",
         "2222", "", "/", "/var/log", false},
        {"sftp://[FE80::1]:22/srv", "sftp", "sftp", "host", "fe80::1", "", "", "", "", "", "/",
         "/srv", false},
        {"ftp://FTP.Example:21/pub/files", "ftp", "ftp", "host", "ftp.example", "", "", "", "", "",
         "/", "/pub/files", false},
        {"ftps://ftp.example:2121/dir", "ftps", "ftps", "host", "ftp.example", "", "", "", "2121",
         "", "/", "/dir", false},
        {"ftpis://[::1]:990/", "ftpis", "ftpis", "host", "::1", "", "", "", "", "", "/", "/",
         false},
        {"dav://Server.Local:80/webdav/docs/", "dav", "dav", "host", "server.local", "", "", "", "",
         "false", "/webdav/docs", "/", false},
        {"davs://alice@Cloud.Example:443/remote.php/dav/files/alice/", "davs", "dav", "host",
         "cloud.example", "", "alice", "", "", "true", "/remote.php/dav/files/alice", "/", false},
        {"davs://[2001:DB8::2]:8443/dav", "davs", "dav", "host", "[2001:db8::2]", "", "", "",
         "8443", "true", "/dav", "/", false},
        {"smb://nas/My%20Share/dir%20one/a%20b", "smb", "smb-share", "server", "nas", "my share",
         "", "", "", "", "/", "/dir one/a b", false},
    }};

    for (const Row& row : rows) {
        CAPTURE(row.uri);
        const auto parsed = parse_gvfs_uri(row.uri);
        REQUIRE(parsed.has_value());
        CHECK(parsed->scheme == row.scheme);
        CHECK(parsed->spec.type() == row.type);
        CHECK(parsed->spec.get(row.host_key) == row.host_val);
        CHECK(parsed->spec.get("share") == row.share);
        CHECK(parsed->spec.get("user") == row.user);
        CHECK(parsed->spec.get("domain") == row.domain);
        CHECK(parsed->spec.get("port") == row.port);
        CHECK(parsed->spec.get("ssl") == row.ssl);
        CHECK(parsed->spec.mount_prefix == row.mount_prefix);
        CHECK(parsed->path == row.path);
        CHECK(parsed->had_password == row.had_password);
    }

    for (const std::string_view bare :
         {"smb://NAS", "smb://NAS/", "smb://alice@nas:445/", "smb://[2001:db8::1]"}) {
        CAPTURE(bare);
        const auto parsed = parse_gvfs_uri(bare);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().kind == GvfsErrorKind::invalid_uri);
        CHECK(parsed.error().message.find("smb://server/share") != std::string::npos);
    }
}

TEST_CASE("parse_gvfs_uri strips passwords and rejects malformed escapes and URIs") {
    {
        const auto parsed = parse_gvfs_uri("smb://CORP;alice:SuperSecret@nas/share/dir");
        REQUIRE(parsed.has_value());
        CHECK(parsed->had_password);
        CHECK(parsed->spec.get("domain") == "CORP");
        CHECK(parsed->spec.get("user") == "alice");
        for (const auto& [k, v] : parsed->spec.items) {
            CHECK(k.find("SuperSecret") == std::string::npos);
            CHECK(v.find("SuperSecret") == std::string::npos);
        }
        CHECK(parsed->path == "/dir");
    }
    {
        const auto parsed = parse_gvfs_uri("sftp://bob:p%40ss@example.com/home");
        REQUIRE(parsed.has_value());
        CHECK(parsed->had_password);
        CHECK(parsed->spec.get("user") == "bob");
        for (const auto& [k, v] : parsed->spec.items) {
            CHECK(v.find("p@ss") == std::string::npos);
            CHECK(v.find("p%40ss") == std::string::npos);
        }
    }
    {
        const auto parsed = parse_gvfs_uri("davs://user:@cloud.example/dav");
        REQUIRE(parsed.has_value());
        CHECK_FALSE(parsed->had_password);
        CHECK(parsed->spec.get("user") == "user");
    }

    const std::array<const char*, 18> invalid{
        "",
        "http://example.com/",
        "file:///tmp",
        "smb:/nas/share",
        "smb:///share",
        "sftp:///home",
        "davs://",
        "smb://nas/bad%2Fshare",
        "smb://nas/bad%2fshare",
        "smb://nas/share/sub%2Ffile",
        "smb://nas/share%00evil",
        "sftp://user%00x@host/dir",
        "smb://nas/share%2",
        "smb://nas/share%GG",
        "smb://[::1/share",
        "smb://[notipv6]/share",
        "sftp://host:0/dir",
        "sftp://host:99999/dir",
    };
    for (const char* uri : invalid) {
        CAPTURE(uri);
        const auto parsed = parse_gvfs_uri(uri);
        CHECK_FALSE(parsed.has_value());
        if (!parsed) {
            CHECK(parsed.error().kind == GvfsErrorKind::invalid_uri);
        }
    }
}

TEST_CASE("write_gvfs_mount_spec encodes prefix and values as NUL-terminated byte arrays") {
    const auto parsed = parse_gvfs_uri("davs://alice@cloud.example/remote.php/dav/files/alice");
    REQUIRE(parsed.has_value());

    dbus::Writer w;
    REQUIRE(write_gvfs_mount_spec(w, parsed->spec).has_value());
    REQUIRE(w.finish().has_value());
    CHECK(w.body_signature() == "(aya{sv})");

    dbus::Reader r{w.data(), w.body_signature(), std::endian::little, 0};
    REQUIRE(r.enter_struct().has_value());
    const auto prefix = r.bytes();
    REQUIRE(prefix.has_value());
    REQUIRE_FALSE(prefix->empty());
    CHECK(prefix->back() == std::byte{0});
    CHECK(bytes_to_text(*prefix) == "/remote.php/dav/files/alice");

    REQUIRE(r.enter_array().has_value());
    std::vector<std::pair<std::string, std::string>> decoded;
    while (!r.at_end()) {
        REQUIRE(r.enter_dict_entry().has_value());
        const auto key = r.string();
        REQUIRE(key.has_value());
        const auto sig = r.enter_variant();
        REQUIRE(sig.has_value());
        CHECK(*sig == "ay");
        const auto val = r.bytes();
        REQUIRE(val.has_value());
        REQUIRE_FALSE(val->empty());
        CHECK(val->back() == std::byte{0});
        decoded.emplace_back(std::string{*key}, bytes_to_text(*val));
        REQUIRE(r.leave().has_value());
        REQUIRE(r.leave().has_value());
    }
    REQUIRE(r.leave().has_value());
    REQUIRE(r.leave().has_value());
    REQUIRE(r.finish().has_value());
    CHECK(decoded == parsed->spec.items);
}

TEST_CASE("validate_gvfs_fuse_path and parse_gvfs_mounts reject untrusted paths and bad frames") {
    const std::filesystem::path root{"/run/user/1000/gvfs"};
    std::filesystem::path out;

    CHECK(
        validate_gvfs_fuse_path("/run/user/1000/gvfs/smb-share:server=nas,share=media", root, out));
    CHECK(out == "/run/user/1000/gvfs/smb-share:server=nas,share=media");

    CHECK_FALSE(validate_gvfs_fuse_path("", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/tmp/outside", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/..", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/.", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/../other", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/nested/child", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs2/share", root, out));
    CHECK_FALSE(validate_gvfs_fuse_path("/run/user/1000/gvfs/bad\nname", root, out));

    // A ListMounts2 reply with one good entry, one entry outside gvfs/, and one empty-FUSE entry:
    // bad entry is skipped, good and empty-FUSE entries are kept.
    WireMountEntry good;
    good.dbus_id = ":1.10";
    good.object_path = "/org/gtk/vfs/mount/1";
    good.fuse_mountpoint = "/run/user/1000/gvfs/smb-share:server=nas,share=media";
    good.spec = make_smb_spec("nas", "media");

    WireMountEntry evil = good;
    evil.dbus_id = ":1.11";
    evil.object_path = "/org/gtk/vfs/mount/2";
    evil.fuse_mountpoint = "/tmp/outside";

    WireMountEntry no_fuse = good;
    no_fuse.dbus_id = ":1.12";
    no_fuse.object_path = "/org/gtk/vfs/mount/3";
    no_fuse.fuse_mountpoint = "";

    dbus::Writer body;
    REQUIRE(body.open_array("(sossssssbay(aya{sv})ay)").has_value());
    write_mount_entry(body, good);
    write_mount_entry(body, evil);
    write_mount_entry(body, no_fuse);
    REQUIRE(body.close().has_value());

    dbus::MessageView view;
    view.header.type = dbus::MessageType::method_return;
    view.header.signature = body.body_signature();
    view.body = body.data();

    const auto parsed = parse_gvfs_mounts(view, root);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 2);
    CHECK((*parsed)[0].dbus_id == ":1.10");
    CHECK((*parsed)[0].fuse_mountpoint == good.fuse_mountpoint);
    CHECK((*parsed)[1].dbus_id == ":1.12");
    CHECK((*parsed)[1].fuse_mountpoint.empty());

    // Wrong signature rejects the whole reply.
    view.header.signature = "a(s)";
    CHECK_FALSE(parse_gvfs_mounts(view, root).has_value());
}

TEST_CASE("Gvfs construction does not auto-start gvfsd; mount() does") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};

    // Attach a D-Bus monitor connection to inspect messages sent toward org.gtk.vfs.Daemon.
    auto mon_res = dbus::Connection::connect(bus_addr);
    REQUIRE(mon_res.has_value());
    auto monitor = std::move(*mon_res);
    const auto deadline = dbus::Connection::Clock::now() + 5s;
    REQUIRE(dbus::run_until(*monitor, [&] { return monitor->ready(); }, deadline));

    bool monitor_ready = false;
    {
        dbus::Writer body;
        REQUIRE(body.open_array("s").has_value());
        REQUIRE(body.close().has_value());
        REQUIRE(body.uint32(0).has_value());
        const dbus::CallParams params{
            .destination = "org.freedesktop.DBus",
            .path = "/org/freedesktop/DBus",
            .interface = "org.freedesktop.DBus.Monitoring",
            .member = "BecomeMonitor",
        };
        REQUIRE(monitor
                    ->call(params, body,
                           [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               REQUIRE(reply.has_value());
                               monitor_ready = true;
                           })
                    .has_value());
        REQUIRE(dbus::run_until(*monitor, [&] { return monitor_ready; }, deadline));
    }

    int calls_to_gvfsd = 0;
    int autostart_calls_to_gvfsd = 0;
    EventLoop loop;
    monitor->set_method_call_handler([&](dbus::ReceivedMessage msg) {
        if (msg.header().destination == kGvfsDaemonName) {
            ++calls_to_gvfsd;
            if ((msg.header().flags & dbus::kNoAutoStart) == 0) {
                ++autostart_calls_to_gvfsd;
            }
        }
    });
    DbusLoop monitor_loop{loop, *monitor, "monitor"};

    Gvfs client{loop, {}, bus_addr, dir.path / "gvfs"};
    run_loop_for(loop, 150ms);
    CHECK(client.available());
    CHECK(client.mounts().empty());
    CHECK(calls_to_gvfsd == 0);
    CHECK(autostart_calls_to_gvfsd == 0);

    // Calling mount() actually invokes MountLocation without kNoAutoStart (allowing activation),
    // which fails with no_gvfs on this bus because no daemon is present.
    bool done = false;
    GvfsError err;
    const auto id =
        client.mount("smb://nas/media", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
    CHECK(id != 0);
    REQUIRE(run_loop_until(loop, [&] { return done && autostart_calls_to_gvfsd == 1; }));
    CHECK(err.kind == GvfsErrorKind::no_gvfs);
    CHECK(autostart_calls_to_gvfsd == 1);
}

TEST_CASE("Gvfs lists mounts with NO_AUTO_START, tracks signals, and skips outside paths") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};

    WireMountEntry initial;
    initial.dbus_id = ":1.50";
    initial.object_path = "/org/gtk/vfs/mount/1";
    initial.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=media").string();
    initial.spec = make_smb_spec("nas", "media");
    daemon.mounts.push_back(initial);

    int changes = 0;
    Gvfs client{loop, [&] { ++changes; }, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));
    CHECK(daemon.list_mounts_calls == 1);
    CHECK(daemon.last_list_no_auto_start);
    CHECK(daemon.last_list_user_visible_only);
    CHECK(changes == 1);

    // Mounted signal with a path outside gvfs_root is ignored.
    WireMountEntry bad;
    bad.dbus_id = ":1.51";
    bad.object_path = "/org/gtk/vfs/mount/2";
    bad.fuse_mountpoint = "/tmp/escape";
    bad.spec = make_smb_spec("evil", "share");
    daemon.emit_mounted(bad);
    run_loop_for(loop, 80ms);
    CHECK(client.mounts().size() == 1);
    CHECK(changes == 1);

    // Mounted signal with a valid path adds to mounts(); Unmounted removes it.
    WireMountEntry second;
    second.dbus_id = ":1.52";
    second.object_path = "/org/gtk/vfs/mount/3";
    second.fuse_mountpoint = (gvfs_root / "dav:host=box,ssl=true,prefix=%2Fdav").string();
    second.spec = make_dav_spec("box", true, "/dav");
    daemon.emit_mounted(second);
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 2; }));
    CHECK(changes == 2);

    daemon.emit_unmounted(initial);
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));
    CHECK(client.mounts()[0].dbus_id == ":1.52");
    CHECK(changes == 3);
}

TEST_CASE("Gvfs mount password retry, default password_save, foreign sender, and second prompt") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_4242"};
    FakeGvfsBackend stranger{loop, bus_addr, ""};  // no org.gtk.vfs.* name

    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    std::string recorded_op_path;
    std::string recorded_source_dbus_id;
    bool stranger_rejected = false;
    int backend_password_attempts = 0;
    std::uint32_t received_save_flag = 99;
    bool mount_finished = false;
    GvfsMountResult mount_result;
    GvfsError mount_error;

    daemon.on_mount_location = [&](MountLocationCall call) {
        // Password from URI must never appear in the MountLocation D-Bus message.
        const std::string_view wire{reinterpret_cast<const char*>(call.raw_bytes.data()),
                                    call.raw_bytes.size()};
        CHECK(wire.find("uri_secret") == std::string_view::npos);
        CHECK(call.source_obj_path.starts_with("/org/nordend/gvfs/op_"));
        recorded_op_path = call.source_obj_path;
        recorded_source_dbus_id = call.source_dbus_id;

        // First, a foreign client tries to call AskPassword on the active MountOperation.
        // Once rejected, the legitimate backend asks for password (attempt 1: wrong, attempt 2:
        // right).
        stranger.send_ask_password(
            call.source_dbus_id, call.source_obj_path, "Phishing prompt", "", "",
            static_cast<std::uint32_t>(GvfsPasswordFlags::need_password),
            [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                REQUIRE_FALSE(reply.has_value());
                CHECK(reply.error().name == "org.freedesktop.DBus.Error.AccessDenied");
                stranger_rejected = true;

                backend.send_ask_password(
                    call.source_dbus_id, call.source_obj_path, "Enter password", "alice",
                    "WORKGROUP",
                    static_cast<std::uint32_t>(GvfsPasswordFlags::need_password |
                                               GvfsPasswordFlags::need_username |
                                               GvfsPasswordFlags::saving_supported),
                    [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> pw_reply) {
                        REQUIRE(pw_reply.has_value());
                        dbus::Reader r = pw_reply->reader();
                        const auto handled = r.boolean();
                        const auto aborted = r.boolean();
                        const auto password = r.string();
                        const auto username = r.string();
                        const auto domain = r.string();
                        const auto anonymous = r.boolean();
                        const auto save = r.uint32();
                        REQUIRE(handled.has_value());
                        REQUIRE(aborted.has_value());
                        REQUIRE(password.has_value());
                        REQUIRE(username.has_value());
                        REQUIRE(domain.has_value());
                        REQUIRE(anonymous.has_value());
                        REQUIRE(save.has_value());
                        REQUIRE(r.finish().has_value());
                        CHECK(*handled);
                        CHECK_FALSE(*aborted);
                        CHECK_FALSE(*anonymous);
                        received_save_flag = *save;
                        ++backend_password_attempts;

                        if (*password == "wrong-pass") {
                            // Retry with a second AskPassword prompt.
                            backend.send_ask_password(
                                call.source_dbus_id, call.source_obj_path, "Try again", "alice",
                                "WORKGROUP",
                                static_cast<std::uint32_t>(GvfsPasswordFlags::need_password),
                                [&, call](
                                    std::expected<dbus::ReceivedMessage, dbus::CallError> reply2) {
                                    REQUIRE(reply2.has_value());
                                    dbus::Reader r2 = reply2->reader();
                                    const auto h2 = r2.boolean();
                                    const auto ab2 = r2.boolean();
                                    const auto pw2 = r2.string();
                                    REQUIRE(h2.has_value());
                                    REQUIRE(ab2.has_value());
                                    REQUIRE(pw2.has_value());
                                    CHECK(*h2);
                                    CHECK_FALSE(*ab2);
                                    CHECK(*pw2 == "good-pass");
                                    ++backend_password_attempts;

                                    WireMountEntry mounted;
                                    mounted.dbus_id = backend.unique_name();
                                    mounted.object_path = "/org/gtk/vfs/mount/1";
                                    mounted.fuse_mountpoint =
                                        (gvfs_root / "smb-share:server=nas,share=media").string();
                                    mounted.spec = call.spec;
                                    daemon.emit_mounted(mounted);
                                    daemon.reply_mount_ok(call);
                                });
                        }
                    });
            });
    };

    int ui_prompts = 0;
    Gvfs::MountCallbacks callbacks;
    callbacks.on_password = [&](const GvfsPasswordPrompt& prompt, Gvfs::AnswerPassword answer) {
        ++ui_prompts;
        CHECK(prompt.message != "Phishing prompt");
        if (ui_prompts == 1) {
            Secret wrong;
            REQUIRE(wrong.append("wrong-pass"));
            GvfsPasswordReply reply;
            reply.username = "alice";
            reply.domain = "WORKGROUP";
            reply.password = &wrong;
            // password_save defaults to never (0).
            CHECK(answer(reply));
            // Answering the same prompt a second time is a no-op returning false.
            CHECK_FALSE(answer(reply));
        } else {
            Secret good;
            REQUIRE(good.append("good-pass"));
            GvfsPasswordReply reply;
            reply.username = "alice";
            reply.domain = "WORKGROUP";
            reply.password = &good;
            CHECK(answer(reply));
        }
    };

    const auto id =
        client.mount("smb://WORKGROUP;alice:uri_secret@nas/media/photos", std::move(callbacks),
                     [&](const GvfsMountResult& res, const GvfsError& err) {
                         mount_result = res;
                         mount_error = err;
                         mount_finished = true;
                     });
    CHECK(id != 0);
    REQUIRE(run_loop_until(loop, [&] { return mount_finished && stranger_rejected; }));

    CHECK_FALSE(mount_error);
    CHECK(ui_prompts == 2);
    CHECK(backend_password_attempts == 2);
    CHECK(received_save_flag == static_cast<std::uint32_t>(GvfsPasswordSave::never));
    CHECK(mount_result.mount.fuse_mountpoint == gvfs_root / "smb-share:server=nas,share=media");
    CHECK(mount_result.folder == gvfs_root / "smb-share:server=nas,share=media" / "photos");

    // After mount finishes, the MountOperation object has been unexported.
    bool after_done_rejected = false;
    backend.send_ask_password(
        recorded_source_dbus_id, recorded_op_path, "Late prompt", "", "", 1,
        [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
            CHECK_FALSE(reply.has_value());
            CHECK(reply.error().name == "org.freedesktop.DBus.Error.UnknownObject");
            after_done_rejected = true;
        });
    REQUIRE(run_loop_until(loop, [&] { return after_done_rejected; }));
}

TEST_CASE("Gvfs AskQuestion, ShowProcesses, and second overlapping prompt rejection") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_5151"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    bool overlap_rejected = false;
    bool question_ok = false;
    bool processes_ok = false;
    bool done = false;
    GvfsError mount_err;
    std::string active_dest;
    std::string active_op_path;

    daemon.on_mount_location = [&](MountLocationCall call) {
        active_dest = call.source_dbus_id;
        active_op_path = call.source_obj_path;
        backend.send_ask_question(
            call.source_dbus_id, call.source_obj_path, "Trust host key?", {"Cancel", "Trust"},
            [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                REQUIRE(reply.has_value());
                dbus::Reader r = reply->reader();
                const auto handled = r.boolean();
                const auto aborted = r.boolean();
                const auto choice = r.uint32();
                REQUIRE(handled.has_value());
                REQUIRE(aborted.has_value());
                REQUIRE(choice.has_value());
                CHECK(*handled);
                CHECK_FALSE(*aborted);
                CHECK(*choice == 1);
                question_ok = true;

                backend.send_show_processes(
                    call.source_dbus_id, call.source_obj_path, "Processes using mount",
                    {"Continue", "Cancel"}, {101, 202},
                    [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> r2) {
                        REQUIRE(r2.has_value());
                        dbus::Reader rd = r2->reader();
                        const auto h2 = rd.boolean();
                        const auto ab2 = rd.boolean();
                        const auto ch2 = rd.uint32();
                        REQUIRE(h2.has_value());
                        REQUIRE(ab2.has_value());
                        REQUIRE(ch2.has_value());
                        CHECK(*h2);
                        CHECK_FALSE(*ab2);
                        CHECK(*ch2 == 0);
                        processes_ok = true;

                        WireMountEntry m;
                        m.dbus_id = backend.unique_name();
                        m.object_path = "/org/gtk/vfs/mount/1";
                        m.fuse_mountpoint = (gvfs_root / "sftp:host=srv").string();
                        m.spec = call.spec;
                        daemon.emit_mounted(m);
                        daemon.reply_mount_ok(call);
                    });
            });
    };

    Gvfs::MountCallbacks cbs;
    cbs.on_question = [&](const GvfsQuestionPrompt& p, Gvfs::AnswerChoice answer) {
        CHECK(p.message == "Trust host key?");
        REQUIRE(p.choices.size() == 2);
        // While this prompt is open, a second overlapping prompt must be rejected.
        auto shared_answer = std::make_shared<Gvfs::AnswerChoice>(std::move(answer));
        backend.send_ask_question(
            active_dest, active_op_path, "Duplicate prompt", {"A"},
            [&, shared_answer](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                CHECK_FALSE(reply.has_value());
                overlap_rejected = true;
                CHECK((*shared_answer)(GvfsChoiceReply{.aborted = false, .choice = 1}));
                CHECK_FALSE((*shared_answer)(GvfsChoiceReply{.aborted = false, .choice = 0}));
            });
    };
    cbs.on_processes = [&](const GvfsProcessesPrompt& p, Gvfs::AnswerChoice answer) {
        CHECK(p.message == "Processes using mount");
        CHECK(p.pids == std::vector<std::int32_t>{101, 202});
        CHECK(answer(GvfsChoiceReply{.aborted = false, .choice = 0}));
    };

    client.mount("sftp://srv/", std::move(cbs), [&](const GvfsMountResult&, const GvfsError& e) {
        mount_err = e;
        done = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return done && overlap_rejected; }));
    CHECK_FALSE(mount_err);
    CHECK(question_ok);
    CHECK(processes_ok);

    // Answering aborted to AskPassword cancels immediately like cancel_mount(): a follow-up prompt
    // hits UnknownObject, and if the backend still mounts as guest anyway, it is unmounted.
    int aborted_ui_prompts = 0;
    int abort_done_calls = 0;
    bool second_prompt_rejected = false;
    GvfsError abort_mount_err;

    daemon.on_mount_location = [&](MountLocationCall call) {
        backend.send_ask_password(
            call.source_dbus_id, call.source_obj_path, "Password for guest share", "", "", 1,
            [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> r1) {
                REQUIRE(r1.has_value());
                dbus::Reader rd = r1->reader();
                const auto h = rd.boolean();
                const auto ab = rd.boolean();
                REQUIRE(h.has_value());
                REQUIRE(ab.has_value());
                CHECK(*h);
                CHECK(*ab);

                // MountOperation has already been unexported.
                backend.send_ask_password(
                    call.source_dbus_id, call.source_obj_path, "Follow-up prompt", "", "", 1,
                    [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> r2) {
                        CHECK_FALSE(r2.has_value());
                        CHECK(r2.error().name == "org.freedesktop.DBus.Error.UnknownObject");
                        second_prompt_rejected = true;

                        // Backend ignores aborted and mounts as guest anyway: must be unmounted.
                        WireMountEntry guest;
                        guest.dbus_id = backend.unique_name();
                        guest.object_path = "/org/gtk/vfs/mount/2";
                        guest.fuse_mountpoint =
                            (gvfs_root / "smb-share:server=localhost,share=guest").string();
                        guest.spec = call.spec;
                        daemon.emit_mounted(guest);
                        daemon.reply_mount_ok(call);
                    });
            });
    };

    Gvfs::MountCallbacks abort_cbs;
    abort_cbs.on_password = [&](const GvfsPasswordPrompt&, Gvfs::AnswerPassword answer) {
        ++aborted_ui_prompts;
        CHECK(answer(GvfsPasswordReply{.aborted = true}));
        CHECK_FALSE(answer(GvfsPasswordReply{.aborted = true}));
    };
    client.mount("smb://localhost/guest", std::move(abort_cbs),
                 [&](const GvfsMountResult&, const GvfsError& e) {
                     ++abort_done_calls;
                     abort_mount_err = e;
                 });
    REQUIRE(run_loop_until(loop, [&] {
        return abort_done_calls == 1 && second_prompt_rejected && backend.unmount_calls == 1;
    }));
    run_loop_for(loop, 50ms);
    CHECK(aborted_ui_prompts == 1);
    CHECK(abort_done_calls == 1);
    CHECK(abort_mount_err.kind == GvfsErrorKind::cancelled);
    CHECK(backend.last_unmount_flags == 0);
}

TEST_CASE("Gvfs cancel during open prompt aborts immediately and ignores late reply") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_6161"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    bool backend_saw_aborted = false;
    int done_calls = 0;
    GvfsError done_error;
    Gvfs::AnswerPassword saved_answer;

    daemon.on_mount_location = [&](MountLocationCall call) {
        backend.send_ask_password(
            call.source_dbus_id, call.source_obj_path, "Password?", "", "", 1,
            [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                REQUIRE(reply.has_value());
                dbus::Reader r = reply->reader();
                const auto handled = r.boolean();
                const auto aborted = r.boolean();
                REQUIRE(handled.has_value());
                REQUIRE(aborted.has_value());
                CHECK(*handled);
                CHECK(*aborted);
                backend_saw_aborted = true;
                // Late error reply from MountLocation after cancellation must be ignored.
                daemon.reply_mount_error(call, kGioFailedHandled, "Password dialog cancelled");
            });
    };

    Gvfs::MountId mount_id = 0;
    Gvfs::MountCallbacks cbs;
    cbs.on_password = [&](const GvfsPasswordPrompt&, Gvfs::AnswerPassword answer) {
        saved_answer = std::move(answer);
        client.cancel_mount(mount_id);
        // Answering after cancel must safely return false.
        CHECK_FALSE(saved_answer(GvfsPasswordReply{}));
    };

    mount_id = client.mount("smb://nas/media", std::move(cbs),
                            [&](const GvfsMountResult&, const GvfsError& e) {
                                ++done_calls;
                                done_error = e;
                            });
    REQUIRE(run_loop_until(loop, [&] { return done_calls == 1 && backend_saw_aborted; }));
    run_loop_for(loop, 80ms);
    CHECK(done_calls == 1);
    CHECK(done_error.kind == GvfsErrorKind::cancelled);
}

TEST_CASE("Gvfs cancel without prompt leaves a late mount alone") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_7171"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    MountLocationCall held_call;
    bool got_call = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        held_call = std::move(call);
        got_call = true;
    };

    int done_calls = 0;
    GvfsError done_error;
    const auto id =
        client.mount("smb://nas/slow", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            ++done_calls;
            done_error = e;
        });
    REQUIRE(run_loop_until(loop, [&] { return got_call; }));

    client.cancel_mount(id);
    CHECK(done_calls == 1);
    CHECK(done_error.kind == GvfsErrorKind::cancelled);

    // gvfs never prompted our MountOperation, so even if MountLocation succeeds later (e.g.
    // attached to another client's mount), Nordend must leave it alone.
    WireMountEntry late_mount;
    late_mount.dbus_id = backend.unique_name();
    late_mount.object_path = "/org/gtk/vfs/mount/7";
    late_mount.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=slow").string();
    late_mount.spec = held_call.spec;
    daemon.emit_mounted(late_mount);
    daemon.reply_mount_ok(held_call);

    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));
    run_loop_for(loop, 200ms);
    CHECK(backend.unmount_calls == 0);
    CHECK(done_calls == 1);
}

TEST_CASE("a mount another program made after our cancel is left alone") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";
    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_7171"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));
    MountLocationCall held;
    bool got = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        held = std::move(call);
        got = true;
    };
    const auto id =
        client.mount("smb://nas/slow", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return got; }));
    client.cancel_mount(id);

    // Ours still unanswered; the mount is another client's.
    WireMountEntry theirs;
    theirs.dbus_id = backend.unique_name();
    theirs.object_path = "/org/gtk/vfs/mount/7";
    theirs.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=slow").string();
    theirs.spec = held.spec;
    daemon.emit_mounted(theirs);
    run_loop_for(loop, 300ms);
    CHECK(backend.unmount_calls == 0);
}

TEST_CASE("a FUSE path registered just after the mount is found") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";
    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_9191"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));
    daemon.on_mount_location = [&](MountLocationCall call) {
        if (!daemon.mounts.empty()) {
            daemon.reply_mount_error(call, kGioAlreadyMounted, "Location is already mounted");
            return;
        }
        WireMountEntry m;
        m.dbus_id = backend.unique_name();
        m.object_path = "/org/gtk/vfs/mount/2";
        m.spec = call.spec;
        daemon.emit_mounted(m);  // gvfsd-fuse has not registered yet
        m.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=cold").string();
        daemon.mounts = {m};  // now it has: gvfsd sends no signal for that
        daemon.reply_mount_ok(call);
    };
    for (int attempt = 1; attempt <= 2; ++attempt) {
        CAPTURE(attempt);
        bool done = false;
        GvfsError err;
        client.mount("smb://nas/cold", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK_FALSE(err);
    }
}

TEST_CASE("Gvfs retries delayed FUSE path registration and cancels while waiting") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";
    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_9192"};
    const Gvfs::Timeouts fast{
        .call = 2000ms,
        .mount = 5000ms,
        .fuse_retry_interval = 30ms,
        .fuse_retry_attempts = 8,
    };
    Gvfs client{
        loop, {}, bus_addr, gvfs_root, Gvfs::kDefaultReconnectInitial, Gvfs::kDefaultReconnectMax,
        fast};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    // 1. FUSE path appears after two empty ListMounts2 replies.
    const std::filesystem::path expected = gvfs_root / "smb-share:server=nas,share=delayed";
    daemon.on_mount_location = [&](MountLocationCall call) {
        WireMountEntry m;
        m.dbus_id = backend.unique_name();
        m.object_path = "/org/gtk/vfs/mount/3";
        m.spec = call.spec;
        daemon.mounts = {m};
        daemon.emit_mounted(m);
        daemon.reply_mount_ok(call);
        loop.add_timer(75ms, 0ms, [&, expected] {
            if (!daemon.mounts.empty()) {
                daemon.mounts[0].fuse_mountpoint = expected.string();
            }
        });
    };
    {
        bool done = false;
        GvfsMountResult res;
        GvfsError err;
        client.mount("smb://nas/delayed", {}, [&](const GvfsMountResult& r, const GvfsError& e) {
            res = r;
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK_FALSE(err);
        CHECK(res.folder == expected);
        CHECK(daemon.list_mounts_calls >= 3);
    }

    // 2. Cancelling during FUSE retry wait stops immediately with cancelled.
    daemon.mounts.clear();
    daemon.on_mount_location = [&](MountLocationCall call) {
        WireMountEntry m;
        m.dbus_id = backend.unique_name();
        m.object_path = "/org/gtk/vfs/mount/4";
        m.spec = call.spec;
        daemon.mounts = {m};
        daemon.emit_mounted(m);
        daemon.reply_mount_ok(call);
    };
    {
        bool done = false;
        GvfsError err;
        const int before = daemon.list_mounts_calls;
        const auto id = client.mount("smb://nas/still-empty", {},
                                     [&](const GvfsMountResult&, const GvfsError& e) {
                                         err = e;
                                         done = true;
                                     });
        REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls > before; }));
        client.cancel_mount(id);
        CHECK(done);
        CHECK(err.kind == GvfsErrorKind::cancelled);
    }
}

TEST_CASE("Gvfs retries once when a mount fails without prompting right after cancel") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";
    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_9193"};
    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    // 1. Cancel call 1 while unanswered; call 2 attaches and fails without prompt -> retries once.
    int calls = 0;
    MountLocationCall call1;
    daemon.on_mount_location = [&](MountLocationCall call) {
        ++calls;
        if (calls == 1) {
            call1 = std::move(call);
            return;
        }
        if (calls == 2) {
            daemon.reply_mount_error(call1, kGioPermissionDenied, "Password dialog cancelled");
            daemon.reply_mount_error(call, kGioPermissionDenied, "Password dialog cancelled");
            return;
        }
        WireMountEntry m;
        m.dbus_id = backend.unique_name();
        m.object_path = "/org/gtk/vfs/mount/1";
        m.fuse_mountpoint = (gvfs_root / "sftp:host=retry").string();
        m.spec = call.spec;
        daemon.mounts = {m};
        daemon.emit_mounted(m);
        daemon.reply_mount_ok(call);
    };
    const auto id1 =
        client.mount("sftp://retry/", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return calls == 1; }));
    client.cancel_mount(id1);

    bool done1 = false;
    GvfsError err1;
    client.mount("sftp://retry/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
        err1 = e;
        done1 = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return done1; }));
    CHECK_FALSE(err1);
    CHECK(calls == 3);

    // 2. If the single retry also fails without prompt, do not loop.
    calls = 0;
    daemon.on_mount_location = [&](MountLocationCall call) {
        ++calls;
        if (calls == 1) {
            call1 = std::move(call);
            return;
        }
        if (calls == 2) {
            daemon.reply_mount_error(call1, kGioPermissionDenied, "Password dialog cancelled");
        }
        daemon.reply_mount_error(call, kGioPermissionDenied, "Permission denied");
    };
    const auto id2 =
        client.mount("sftp://loopcheck/", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return calls == 1; }));
    client.cancel_mount(id2);

    bool done2 = false;
    GvfsError err2;
    client.mount("sftp://loopcheck/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
        err2 = e;
        done2 = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return done2; }));
    CHECK(err2.kind == GvfsErrorKind::auth_failed);
    CHECK(calls == 3);

    // 3. A failure after a prompt is never retried, and a different URI is never retried.
    calls = 0;
    daemon.on_mount_location = [&](MountLocationCall call) {
        ++calls;
        if (calls == 1) {
            call1 = std::move(call);
            return;
        }
        if (calls == 2) {
            daemon.reply_mount_error(call1, kGioPermissionDenied, "Cancelled");
            backend.send_ask_password(
                call.source_dbus_id, call.source_obj_path, "Password", "", "", 1,
                [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError>) {
                    daemon.reply_mount_error(call, kGioPermissionDenied, "Wrong password");
                });
            return;
        }
        daemon.reply_mount_error(call, kGioPermissionDenied, "Unexpected");
    };
    const auto id3 =
        client.mount("sftp://prompted/", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return calls == 1; }));
    client.cancel_mount(id3);

    Gvfs::MountCallbacks cbs;
    cbs.on_password = [](const GvfsPasswordPrompt&, Gvfs::AnswerPassword answer) {
        nordend::core::Secret s;
        s.append("bad");
        answer({.aborted = false, .password = &s});
    };
    bool done3 = false;
    GvfsError err3;
    client.mount("sftp://prompted/", std::move(cbs),
                 [&](const GvfsMountResult&, const GvfsError& e) {
                     err3 = e;
                     done3 = true;
                 });
    REQUIRE(run_loop_until(loop, [&] { return done3; }));
    CHECK(err3.kind == GvfsErrorKind::auth_failed);
    CHECK(calls == 2);

    // Different address does not inherit the cancel retry.
    calls = 0;
    daemon.on_mount_location = [&](MountLocationCall call) {
        ++calls;
        if (calls == 1) {
            call1 = std::move(call);
            return;
        }
        daemon.reply_mount_error(call, kGioPermissionDenied, "Denied");
    };
    const auto id4 =
        client.mount("sftp://other-a/", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return calls == 1; }));
    client.cancel_mount(id4);

    bool done4 = false;
    GvfsError err4;
    client.mount("sftp://other-b/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
        err4 = e;
        done4 = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return done4; }));
    CHECK(err4.kind == GvfsErrorKind::auth_failed);
    CHECK(calls == 2);
}

TEST_CASE("Gvfs cancel does not unmount a pre-existing share mounted by another user") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend other_backend{loop, bus_addr, "org.gtk.vfs.mountpoint_7201"};
    FakeGvfsBackend our_backend{loop, bus_addr, "org.gtk.vfs.mountpoint_7202"};

    // Pre-existing mount owned by another user before our mount request starts.
    WireMountEntry other_user_mount;
    other_user_mount.dbus_id = other_backend.unique_name();
    other_user_mount.object_path = "/org/gtk/vfs/mount/1";
    other_user_mount.fuse_mountpoint =
        (gvfs_root / "smb-share:server=nas,share=photos,user=other").string();
    other_user_mount.spec = make_smb_spec("nas", "photos", "other");
    daemon.mounts.push_back(other_user_mount);

    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));

    // 1. Bookmark without user cancelled; late OK reply with no new mount must NOT unmount other's.
    MountLocationCall call1;
    bool got_call1 = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        call1 = std::move(call);
        got_call1 = true;
    };
    const auto id1 =
        client.mount("smb://nas/photos", {}, [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return got_call1; }));
    client.cancel_mount(id1);
    // Late Mounted signal re-announcing the pre-existing mount plus late OK reply.
    daemon.emit_mounted(other_user_mount);
    daemon.reply_mount_ok(call1);

    // 2. Second cancelled mount was prompted on our object and creates a brand-new mount for "me":
    // Mounted alone does not unmount, and our own late OK reply unmounts only ours.
    MountLocationCall call2;
    bool got_call2 = false;
    bool asked2 = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        call2 = std::move(call);
        got_call2 = true;
        our_backend.send_ask_password(call2.source_dbus_id, call2.source_obj_path, "Password", "",
                                      "", 1,
                                      [](std::expected<dbus::ReceivedMessage, dbus::CallError>) {});
    };
    Gvfs::MountCallbacks cbs2;
    cbs2.on_password = [&](const GvfsPasswordPrompt&, Gvfs::AnswerPassword) { asked2 = true; };
    const auto id2 = client.mount("smb://nas/photos", std::move(cbs2),
                                  [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return got_call2 && asked2; }));
    client.cancel_mount(id2);

    WireMountEntry our_late_mount;
    our_late_mount.dbus_id = our_backend.unique_name();
    our_late_mount.object_path = "/org/gtk/vfs/mount/2";
    our_late_mount.fuse_mountpoint =
        (gvfs_root / "smb-share:server=nas,share=photos,user=me").string();
    our_late_mount.spec = make_smb_spec("nas", "photos", "me");
    daemon.emit_mounted(our_late_mount);
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 2; }));
    CHECK(our_backend.unmount_calls == 0);
    daemon.reply_mount_ok(call2);

    REQUIRE(run_loop_until(loop, [&] { return our_backend.unmount_calls == 1; }));
    CHECK(other_backend.unmount_calls == 0);
}

TEST_CASE("Gvfs cancel leaves mount untouched when initial mount list is unknown") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    daemon.fail_list_mounts = true;
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_7203"};

    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    MountLocationCall held;
    bool got_call = false;
    bool asked = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        held = std::move(call);
        got_call = true;
        backend.send_ask_password(held.source_dbus_id, held.source_obj_path, "Password", "", "", 1,
                                  [](std::expected<dbus::ReceivedMessage, dbus::CallError>) {});
    };
    Gvfs::MountCallbacks cbs;
    cbs.on_password = [&](const GvfsPasswordPrompt&, Gvfs::AnswerPassword) { asked = true; };
    const auto id = client.mount("smb://nas/photos", std::move(cbs),
                                 [](const GvfsMountResult&, const GvfsError&) {});
    REQUIRE(run_loop_until(loop, [&] { return got_call && asked; }));
    client.cancel_mount(id);

    // Now daemon recovers and reports a mount: since baseline before mount was unknown, leave it.
    daemon.fail_list_mounts = false;
    WireMountEntry m;
    m.dbus_id = backend.unique_name();
    m.object_path = "/org/gtk/vfs/mount/1";
    m.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=photos").string();
    m.spec = make_smb_spec("nas", "photos");
    daemon.emit_mounted(m);
    daemon.reply_mount_ok(held);

    // Wait for client to process the Mounted signal, then verify no unmount was sent.
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));
    // Synchronize bus round-trip with a benign marker mount.
    WireMountEntry marker;
    marker.dbus_id = ":1.999";
    marker.object_path = "/org/gtk/vfs/mount/99";
    marker.fuse_mountpoint = (gvfs_root / "sftp:host=marker").string();
    marker.spec.mount_prefix = "/";
    marker.spec.set("type", "sftp");
    marker.spec.set("host", "marker");
    daemon.emit_mounted(marker);
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 2; }));
    CHECK(backend.unmount_calls == 0);
}

TEST_CASE("Gvfs daemon vanishing clears mounts and fails in-flight mounts") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    auto daemon = std::make_unique<FakeGvfsDaemon>(loop, bus_addr);
    WireMountEntry existing;
    existing.dbus_id = ":1.80";
    existing.object_path = "/org/gtk/vfs/mount/1";
    existing.fuse_mountpoint = (gvfs_root / "smb-share:server=nas,share=media").string();
    existing.spec = make_smb_spec("nas", "media");
    daemon->mounts.push_back(existing);

    bool mount_received = false;
    daemon->on_mount_location = [&](MountLocationCall) { mount_received = true; };

    int changes = 0;
    Gvfs client{loop, [&] { ++changes; }, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));

    bool done = false;
    GvfsError err;
    client.mount("sftp://box/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
        err = e;
        done = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return mount_received; }));

    daemon->disconnect();
    REQUIRE(run_loop_until(loop, [&] { return done && client.mounts().empty(); }));
    CHECK(err.kind == GvfsErrorKind::no_gvfs);
    CHECK(changes == 2);
}

TEST_CASE("Gvfs mount timeout pauses while waiting for user input") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_8181"};

    const Gvfs::Timeouts fast{.call = 2000ms, .mount = 250ms};
    Gvfs client{
        loop, {}, bus_addr, gvfs_root, Gvfs::kDefaultReconnectInitial, Gvfs::kDefaultReconnectMax,
        fast};
    REQUIRE(run_loop_until(loop, [&] { return daemon.list_mounts_calls == 1; }));

    // Case 1: server hangs immediately without prompting -> timeout.
    daemon.on_mount_location = [](MountLocationCall) {};
    bool done1 = false;
    GvfsError err1;
    client.mount("sftp://hung/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
        err1 = e;
        done1 = true;
    });
    REQUIRE(run_loop_until(loop, [&] { return done1; }, 2000ms));
    CHECK(err1.kind == GvfsErrorKind::timeout);

    // Case 2: server prompts quickly, user waits 500 ms (2 * mount timeout) without timing out,
    // then server hangs after the user's answer -> timeout resumes and fires.
    daemon.on_mount_location = [&](MountLocationCall call) {
        backend.send_ask_question(call.source_dbus_id, call.source_obj_path, "Confirm?", {"OK"},
                                  [](std::expected<dbus::ReceivedMessage, dbus::CallError>) {
                                      // Intentionally hang MountLocation after receiving the user's
                                      // answer.
                                  });
    };

    bool done2 = false;
    GvfsError err2;
    bool answered = false;
    Gvfs::MountCallbacks cbs;
    cbs.on_question = [&](const GvfsQuestionPrompt&, Gvfs::AnswerChoice answer) {
        loop.add_timer(500ms, 0ms, [&, answer = std::move(answer)] {
            CHECK_FALSE(done2);  // must NOT have timed out while waiting for user
            answered = true;
            CHECK(answer(GvfsChoiceReply{.aborted = false, .choice = 0}));
        });
    };
    client.mount("sftp://prompt-then-hang/", std::move(cbs),
                 [&](const GvfsMountResult&, const GvfsError& e) {
                     err2 = e;
                     done2 = true;
                 });
    REQUIRE(run_loop_until(loop, [&] { return done2; }, 3000ms));
    CHECK(answered);
    CHECK(err2.kind == GvfsErrorKind::timeout);

    // Case 3: gvfs aborts an open prompt via Aborted and then goes silent -> timeout restarts.
    bool aborted_ack = false;
    daemon.on_mount_location = [&](MountLocationCall call) {
        backend.send_ask_question(call.source_dbus_id, call.source_obj_path, "Confirm?", {"OK"},
                                  [](std::expected<dbus::ReceivedMessage, dbus::CallError>) {});
        loop.add_timer(50ms, 0ms, [&, dest = call.source_dbus_id, op_path = call.source_obj_path] {
            backend.send_aborted(dest, op_path,
                                 [&](std::expected<dbus::ReceivedMessage, dbus::CallError> rep) {
                                     aborted_ack = rep.has_value();
                                 });
        });
    };
    bool done3 = false;
    GvfsError err3;
    Gvfs::MountCallbacks cbs3;
    cbs3.on_question = [](const GvfsQuestionPrompt&, Gvfs::AnswerChoice) {};
    client.mount("sftp://aborted-then-hang/", std::move(cbs3),
                 [&](const GvfsMountResult&, const GvfsError& e) {
                     err3 = e;
                     done3 = true;
                 });
    REQUIRE(run_loop_until(loop, [&] { return done3; }, 3000ms));
    CHECK(aborted_ack);
    CHECK(err3.kind == GvfsErrorKind::timeout);
}

TEST_CASE("Gvfs handles no_fuse, AlreadyMounted, busy unmount, and gvfs error kinds") {
    const TempDir dir;
    const std::filesystem::path sock = dir.path / "bus";
    const PrivateBus private_bus{sock};
    if (!private_bus.running()) {
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = dir.path / "gvfs";

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr, "org.gtk.vfs.mountpoint_9191"};

    WireMountEntry existing_dav;
    existing_dav.dbus_id = backend.unique_name();
    existing_dav.object_path = "/org/gtk/vfs/mount/1";
    existing_dav.fuse_mountpoint = (gvfs_root / "dav:host=cloud,ssl=true,prefix=%2Fdav").string();
    existing_dav.spec = make_dav_spec("cloud", true, "/dav");
    daemon.mounts.push_back(existing_dav);

    Gvfs client{loop, {}, bus_addr, gvfs_root};
    REQUIRE(run_loop_until(loop, [&] { return client.mounts().size() == 1; }));

    // 1. AlreadyMounted returns success with the folder from the list (plus subpath).
    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call, kGioAlreadyMounted, "Location is already mounted");
    };
    {
        bool done = false;
        GvfsMountResult res;
        GvfsError err;
        client.mount("davs://cloud/dav/docs", {},
                     [&](const GvfsMountResult& r, const GvfsError& e) {
                         res = r;
                         err = e;
                         done = true;
                     });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK_FALSE(err);
        CHECK(res.mount.fuse_mountpoint == existing_dav.fuse_mountpoint);
        CHECK(res.folder == std::filesystem::path{existing_dav.fuse_mountpoint} / "docs");
    }

    // 2. Empty fuse_mountpoint (missing gvfs-fuse) returns GvfsErrorKind::no_fuse.
    daemon.on_mount_location = [&](MountLocationCall call) {
        WireMountEntry m;
        m.dbus_id = backend.unique_name();
        m.object_path = "/org/gtk/vfs/mount/2";
        m.fuse_mountpoint = "";
        m.spec = call.spec;
        daemon.mounts.push_back(m);
        daemon.emit_mounted(m);
        daemon.reply_mount_ok(call);
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("smb://nas/nofuse", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::no_fuse);
    }

    // 3. Missing backend (G_IO_ERROR_NOT_MOUNTED=16 and G_SPAWN_ERROR_NOENT=8) -> no_backend;
    // G_IO_ERROR_NOT_SUPPORTED (15) carries the gvfs error text as other.
    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call, kGioNotMounted, "Location is not mountable");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("smb://nas/missing", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::no_backend);
    }

    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(
            call, "org.gtk.GDBus.UnmappedGError.Quark._g_2dexec_2derror_2dquark.Code8",
            "Failed to execute child process");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("smb://nas/missing-bin", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::no_backend);
    }

    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call, kGioNotSupported, "Server does not support TLS");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("ftps://ftp.example/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::other);
        CHECK(err.message == "Server does not support TLS");
    }

    // 4. Auth refused -> auth_failed; other gvfs error -> other with gvfs text.
    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call, kGioPermissionDenied, "Permission denied");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("sftp://nas/", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::auth_failed);
    }

    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call,
                                 "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code0",
                                 "Failed to mount Windows share: Permission denied");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("smb://nas/private", {}, [&](const GvfsMountResult&, const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::auth_failed);
    }

    daemon.on_mount_location = [&](MountLocationCall call) {
        daemon.reply_mount_error(call, kGioHostNotFound, "Name or service not known");
    };
    {
        bool done = false;
        GvfsError err;
        client.mount("sftp://unknown.invalid/", {},
                     [&](const GvfsMountResult&, const GvfsError& e) {
                         err = e;
                         done = true;
                     });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::other);
        CHECK(err.message == "Name or service not known");
    }

    // 5. Unmount busy -> GvfsErrorKind::busy ("in use"), non-busy -> success, flags == 0.
    backend.unmount_error_name = std::string{kGioBusy};
    backend.unmount_error_message = "File system is busy";
    {
        bool done = false;
        GvfsError err;
        client.unmount(existing_dav.fuse_mountpoint, [&](const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == GvfsErrorKind::busy);
        CHECK(err.message == "in use");
        CHECK(backend.last_unmount_flags == 0);
        CHECK(backend.last_unmount_dbus_id.empty());
        CHECK(backend.last_unmount_obj_path == "/");
    }

    backend.unmount_error_name.clear();
    {
        bool done = false;
        GvfsError err;
        client.unmount(existing_dav.fuse_mountpoint, [&](const GvfsError& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK_FALSE(err);
    }
}

namespace {

std::filesystem::path write_fake_mountinfo(const std::filesystem::path& file,
                                           const std::filesystem::path& mount_point,
                                           std::string_view fs_type) {
    struct stat info{};
    REQUIRE(::stat(mount_point.c_str(), &info) == 0);
    std::ofstream out{file, std::ios::trunc};
    REQUIRE(out.good());
    out << std::format("42 1 {}:{} / {} rw - {} {} rw\n", major(info.st_dev), minor(info.st_dev),
                       mount_point.string(), fs_type, fs_type);
    REQUIRE(out.good());
    return file;
}

void write_file_bytes(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    REQUIRE(out.good());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    REQUIRE(out.good());
}

bool has_temp_part(const std::filesystem::path& dir) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{dir, ec}) {
        if (entry.path().filename().string().starts_with(".nordend-part-")) {
            return true;
        }
    }
    return false;
}

struct DavPushFixture {
    TempDir dir;
    std::filesystem::path sock{dir.path / "bus"};
    PrivateBus private_bus{sock};
    dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    std::filesystem::path gvfs_root{dir.path / "gvfs"};
    std::filesystem::path dav_mount{gvfs_root / "dav:host=cloud.example,ssl=true,prefix=%2Fdav"};
    std::filesystem::path smb_mount{gvfs_root / "smb-share:server=nas,share=media"};
    std::filesystem::path src_dir{dir.path / "src"};
    std::filesystem::path mountinfo_file{dir.path / "mountinfo"};
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    std::unique_ptr<FakeGvfsDaemon> daemon;
    std::unique_ptr<FakeGvfsBackend> backend;
    std::unique_ptr<nordend::platform::LazyGvfs> lazy_gvfs;
    WireMountEntry dav_entry;

    explicit DavPushFixture(Gvfs::Timeouts timeouts = {}) {
        std::filesystem::create_directories(dav_mount);
        std::filesystem::create_directories(smb_mount);
        std::filesystem::create_directories(src_dir);
        write_fake_mountinfo(mountinfo_file, gvfs_root, "fuse.gvfsd-fuse");
        if (!private_bus.running()) {
            return;
        }
        daemon = std::make_unique<FakeGvfsDaemon>(loop, bus_addr);
        backend = std::make_unique<FakeGvfsBackend>(loop, bus_addr, "org.gtk.vfs.mountpoint_5151");
        dav_entry.dbus_id = backend->unique_name();
        dav_entry.object_path = "/org/gtk/vfs/mount/1";
        dav_entry.display_name = "dav on cloud.example";
        dav_entry.stable_name = "dav:host=cloud.example,ssl=true,prefix=%2Fdav";
        dav_entry.fuse_mountpoint = dav_mount.string();
        dav_entry.spec = make_dav_spec("cloud.example", true, "/dav");
        daemon->mounts.push_back(dav_entry);

        lazy_gvfs = std::make_unique<nordend::platform::LazyGvfs>(
            loop, [] {}, bus_addr, gvfs_root, Gvfs::kDefaultReconnectInitial,
            Gvfs::kDefaultReconnectMax, timeouts);
    }

    [[nodiscard]] bool ready() const { return private_bus.running(); }

    void ensure_connected() {
        (void)lazy_gvfs->ensure();
        REQUIRE(run_loop_until(loop, [&] { return lazy_gvfs->client()->mounts().size() == 1; }));
    }
};

}  // namespace

TEST_CASE("gvfs_dav_target recognizes dav and davs shares under fuse.gvfsd-fuse only") {
    const std::string table =
        "35 22 0:35 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "36 22 0:36 / /run/user/1000/kio-fuse-abc rw - fuse.kio-fuse kio-fuse rw\n"
        "37 22 8:1 / / rw - ext4 /dev/sda1 rw\n";

    {
        const auto hit = nordend::fs::gvfs_dav_target(
            table, "/run/user/1000/gvfs/dav:host=cloud,ssl=true,prefix=%2Fdav/sub/.nordend-part-1");
        CHECK(hit.mount_point == "/run/user/1000/gvfs/dav:host=cloud,ssl=true,prefix=%2Fdav");
        CHECK(hit.remote_path == "/sub/.nordend-part-1");
    }
    {
        const auto hit = nordend::fs::gvfs_dav_target(
            table, "/run/user/1000/gvfs/davs:host=cloud/.nordend-part-2");
        CHECK(hit.mount_point == "/run/user/1000/gvfs/davs:host=cloud");
        CHECK(hit.remote_path == "/.nordend-part-2");
    }
    // Share root without a file inside is not a push target.
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/gvfs/dav:host=cloud")
              .mount_point.empty());
    // Other gvfs protocols, kio-fuse, phones and local folders are untouched.
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/gvfs/smb-share:server=nas,share=x/a")
              .mount_point.empty());
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/gvfs/sftp:host=box/a")
              .mount_point.empty());
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/gvfs/ftp:host=box/a")
              .mount_point.empty());
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/gvfs/mtp:host=phone/a")
              .mount_point.empty());
    CHECK(nordend::fs::gvfs_dav_target(table, "/run/user/1000/kio-fuse-abc/webdav/cloud/a")
              .mount_point.empty());
    CHECK(nordend::fs::gvfs_dav_target(table, "/home/user/dav:host=fake/a").mount_point.empty());
}

TEST_CASE("WebDAV Push: regular file, 0-byte file, folder with sidecars, and non-DAV untouched") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }

    // 1. Copy onto SMB mount does not touch LazyGvfs at all (zero connections).
    write_file_bytes(fix.src_dir / "local.txt", "hello-smb");
    {
        auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
        bool done = false;
        nordend::fs::TransferResult res;
        nordend::fs::TransferQueue smb_queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        smb_queue.set_upload_handler(shares.upload);
        smb_queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {"local.txt"},
            .destination = fix.smb_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
        CHECK(res.errors.empty());
        CHECK(read_file_bytes(fix.smb_mount / "local.txt") == "hello-smb");
        CHECK_FALSE(fix.lazy_gvfs->has_client());
    }

    // 2. Connect gvfs and test regular file, 0-byte file, and folder with photo + sidecar.
    fix.ensure_connected();
    std::vector<PushCall> calls;
    fix.backend->on_push = [&](PushCall call) {
        CHECK(call.remote_nul_terminated);
        CHECK(call.local_nul_terminated);
        CHECK(call.local_path.starts_with(std::format("/proc/{}/fd/", ::getpid())));
        CHECK(call.send_progress);
        CHECK(call.flags == 0);
        CHECK_FALSE(call.remove_source);
        CHECK(call.progress_obj_path.starts_with("/org/nordend/gvfs/push_"));
        FakeGvfsBackend::write_pushed_file(call, fix.dav_mount);
        const std::uint64_t size = std::filesystem::file_size(call.local_path);
        fix.backend->send_progress(call.sender, call.progress_obj_path, size, size);
        fix.backend->reply_push_ok(call);
        calls.push_back(std::move(call));
    };

    write_file_bytes(fix.src_dir / "photo.orf", "RAWDATA1234567890");
    write_file_bytes(fix.src_dir / "photo.orf.xmp", "<xmp>edit</xmp>");
    write_file_bytes(fix.src_dir / "empty.bin", "");
    write_file_bytes(fix.src_dir / "Album" / "a.txt", "alpha-file");
    write_file_bytes(fix.src_dir / "Album" / "sub" / "b.txt", "beta-file");

    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    bool done = false;
    nordend::fs::TransferResult result;
    nordend::fs::TransferQueue queue{
        fix.loop,
        [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
           const nordend::fs::TransferProgress&) {},
        [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
            ans(nordend::fs::Resolution::cancel);
        },
        [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
            const nordend::fs::TransferResult& r) {
            result = r;
            done = true;
        },
    };
    queue.set_upload_handler(shares.upload);
    queue.submit({
        .kind = nordend::fs::TransferKind::copy,
        .source = fix.src_dir,
        .names = {"photo.orf", "empty.bin", "Album"},
        .destination = fix.dav_mount,
        .mount_table = fix.mountinfo_file,
        .fstab = {},
        .threads = 2,
    });
    REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
    CHECK(result.errors.empty());
    CHECK_FALSE(result.cancelled);
    CHECK(calls.size() == 5);  // photo.orf, photo.orf.xmp, empty.bin, Album/a.txt, Album/sub/b.txt
    CHECK(read_file_bytes(fix.dav_mount / "photo.orf") == "RAWDATA1234567890");
    CHECK(read_file_bytes(fix.dav_mount / "photo.orf.xmp") == "<xmp>edit</xmp>");
    CHECK(std::filesystem::exists(fix.dav_mount / "empty.bin"));
    CHECK(std::filesystem::file_size(fix.dav_mount / "empty.bin") == 0);
    CHECK(read_file_bytes(fix.dav_mount / "Album" / "a.txt") == "alpha-file");
    CHECK(read_file_bytes(fix.dav_mount / "Album" / "sub" / "b.txt") == "beta-file");
    CHECK_FALSE(has_temp_part(fix.dav_mount));
    CHECK_FALSE(has_temp_part(fix.dav_mount / "Album"));
}

TEST_CASE(
    "WebDAV Push: backwards/oversized progress clamped, foreign sender rejected, object "
    "unexported") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();

    // A separate connection that does NOT own the mount tries to spoof Progress.
    auto rogue_c = dbus::Connection::connect(fix.bus_addr);
    REQUIRE(rogue_c.has_value());
    std::unique_ptr<dbus::Connection> rogue = std::move(*rogue_c);
    REQUIRE(dbus::run_until(
        *rogue, [&] { return rogue->ready(); }, dbus::Connection::Clock::now() + 5s));
    DbusLoop rogue_bus{fix.loop, *rogue, "rogue"};

    const std::string payload(1000, 'X');
    write_file_bytes(fix.src_dir / "data.bin", payload);

    std::string recorded_progress_path;
    std::string recorded_sender;
    bool rogue_denied = false;
    bool after_done_rejected = false;

    fix.backend->on_push = [&](PushCall call) {
        recorded_progress_path = call.progress_obj_path;
        recorded_sender = call.sender;
        FakeGvfsBackend::write_pushed_file(call, fix.dav_mount);

        // Rogue sender tries to inject progress -> must be rejected with AccessDenied.
        dbus::Writer rogue_body;
        REQUIRE(rogue_body.uint64(999).has_value());
        REQUIRE(rogue_body.uint64(1000).has_value());
        REQUIRE(rogue
                    ->call({.destination = call.sender,
                            .path = call.progress_obj_path,
                            .interface = kProgressIface,
                            .member = "Progress"},
                           rogue_body,
                           [&](std::expected<dbus::ReceivedMessage, dbus::CallError> rep) {
                               CHECK_FALSE(rep.has_value());
                               if (!rep) {
                                   CHECK(rep.error().name ==
                                         "org.freedesktop.DBus.Error.AccessDenied");
                               }
                               rogue_denied = true;
                           })
                    .has_value());
        rogue_bus.sync();

        // Owner sends: 600 -> 200 (HTTP restart backwards!) -> 5000 (above size!) -> UINT64_MAX.
        fix.backend->send_progress(call.sender, call.progress_obj_path, 600, 1000);
        fix.backend->send_progress(call.sender, call.progress_obj_path, 200, 1000);
        fix.backend->send_progress(call.sender, call.progress_obj_path, 5000, 1000);
        fix.backend->send_progress(
            call.sender, call.progress_obj_path, UINT64_MAX, UINT64_MAX,
            [&, call](std::expected<dbus::ReceivedMessage, dbus::CallError>) {
                fix.backend->reply_push_ok(call);
            });
    };

    const int raw_fd = ::open((fix.src_dir / "data.bin").c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(raw_fd >= 0);
    std::vector<std::uint64_t> seen_bytes;
    bool done = false;
    GvfsError done_err;
    const Gvfs::PushId id = fix.lazy_gvfs->client()->push(
        Gvfs::PushRequest{
            .mount_point = fix.dav_mount,
            .remote_path = "/.nordend-part-progress-test",
            .part_path = fix.dav_mount / ".nordend-part-progress-test",
            .source_fd = dbus::UniqueFd{raw_fd},
            .size = payload.size(),
        },
        [&](std::uint64_t current, std::uint64_t total) {
            CHECK(total == payload.size());
            CHECK(current <= payload.size());
            if (!seen_bytes.empty()) {
                CHECK(current >= seen_bytes.back());
            }
            seen_bytes.push_back(current);
        },
        [&](const GvfsError& err, bool cleanup) {
            done_err = err;
            CHECK_FALSE(cleanup);
            done = true;
        });
    REQUIRE(id != 0);
    REQUIRE(run_loop_until(fix.loop, [&] { return done && rogue_denied; }));
    CHECK_FALSE(done_err);
    REQUIRE(seen_bytes.size() == 2);
    CHECK(seen_bytes[0] == 600);
    CHECK(seen_bytes[1] == 1000);

    // After completion, progress object path must be unexported.
    fix.backend->send_progress(recorded_sender, recorded_progress_path, 100, 1000,
                               [&](std::expected<dbus::ReceivedMessage, dbus::CallError> rep) {
                                   CHECK_FALSE(rep.has_value());
                                   after_done_rejected = true;
                               });
    REQUIRE(run_loop_until(fix.loop, [&] { return after_done_rejected; }));
}

TEST_CASE("WebDAV Push: mid-transfer server error, size mismatch, and source modified") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);

    auto run_copy = [&](const std::string& name) {
        bool done = false;
        nordend::fs::TransferResult res;
        nordend::fs::TransferQueue queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        queue.set_upload_handler(shares.upload);
        queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {name},
            .destination = fix.dav_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
        return res;
    };

    // 1. Mid-transfer server errors: no space, permission denied, exists, and sanitized raw text.
    write_file_bytes(fix.src_dir / "err.bin", "0123456789");
    fix.backend->on_push = [&](PushCall call) {
        fix.backend->send_progress(call.sender, call.progress_obj_path, 4, 10);
        fix.backend->reply_push_error(call, kGioNoSpace, "Insufficient storage");
    };
    {
        const auto res = run_copy("err.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("err.bin"));
        CHECK(res.errors[0].contains("No space left on the server"));
        CHECK_FALSE(std::filesystem::exists(fix.dav_mount / "err.bin"));
        CHECK_FALSE(has_temp_part(fix.dav_mount));
    }

    fix.backend->on_push = [&](PushCall call) {
        fix.backend->reply_push_error(call, kGioPermissionDenied, "Forbidden");
    };
    {
        const auto res = run_copy("err.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("err.bin"));
        CHECK(res.errors[0].contains("Permission denied"));
    }

    std::filesystem::path preexisting_part;
    fix.backend->on_push = [&](PushCall call) {
        preexisting_part = FakeGvfsBackend::write_pushed_file(call, fix.dav_mount, "not-ours",
                                                              /*use_override=*/true);
        fix.backend->reply_push_error(call, kGioExists, "Target file already exists");
    };
    {
        const auto res = run_copy("err.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("err.bin"));
        CHECK(res.errors[0].contains("Target file already exists"));
        // Exists error must never unlink a pre-existing file we did not create.
        CHECK(read_file_bytes(preexisting_part) == "not-ours");
        std::filesystem::remove(preexisting_part);
    }

    fix.backend->on_push = [&](PushCall call) {
        std::string ugly = "HTTP\x07\n\r\t\xE2\x80\xAE" + std::string(400, 'A');
        fix.backend->reply_push_error(call, "org.gtk.vfs.Error.Server", ugly);
    };
    {
        const auto res = run_copy("err.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("err.bin"));
        CHECK(res.errors[0].size() <= 280);
        CHECK(res.errors[0].find('\n') == std::string::npos);
        CHECK(res.errors[0].find('\x07') == std::string::npos);
        CHECK(res.errors[0].find("\xE2\x80\xAE") == std::string::npos);
    }

    // 2. Post-upload size mismatch: server wrote truncated file, verify_written_file rejects it.
    write_file_bytes(fix.src_dir / "trunc.bin", "0123456789");
    fix.backend->on_push = [&](PushCall call) {
        FakeGvfsBackend::write_pushed_file(call, fix.dav_mount, "0123", /*use_override=*/true);
        fix.backend->reply_push_ok(call);
    };
    {
        const auto res = run_copy("trunc.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("trunc.bin"));
        CHECK(res.errors[0].contains("not the size written"));
        CHECK_FALSE(std::filesystem::exists(fix.dav_mount / "trunc.bin"));
        CHECK_FALSE(has_temp_part(fix.dav_mount));
    }

    // 3. Source modified while being uploaded -> "changed while being copied" and temp cleaned up.
    write_file_bytes(fix.src_dir / "mut.bin", "original-10");
    fix.backend->on_push = [&](PushCall call) {
        FakeGvfsBackend::write_pushed_file(call, fix.dav_mount);
        // Append to source file in place so fd fstat sees new size/mtime.
        std::ofstream mutate{fix.src_dir / "mut.bin", std::ios::binary | std::ios::app};
        mutate << "-edited";
        mutate.flush();
        fix.backend->reply_push_ok(call);
    };
    {
        const auto res = run_copy("mut.bin");
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("mut.bin"));
        CHECK(res.errors[0].contains("changed while being copied"));
        CHECK_FALSE(std::filesystem::exists(fix.dav_mount / "mut.bin"));
        CHECK_FALSE(has_temp_part(fix.dav_mount));
    }
}

TEST_CASE("WebDAV Push: cancel finishes immediately, cleans up late reply, and quit confirms") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    write_file_bytes(fix.src_dir / "big.bin", "payload-for-cancel-test");
    // Unrelated file in destination must never be touched by cleanup.
    write_file_bytes(fix.dav_mount / "keep.txt", "do-not-delete");

    std::optional<PushCall> held_call;
    fix.backend->on_push = [&](PushCall call) { held_call = std::move(call); };

    nordend::fs::DirectoryWatcher watcher{fix.loop};
    nordend::views::Browser browser{
        fix.loop, fix.pool,
        watcher,  nordend::fs::MimeDatabase::load(),
        [] {},    [](nordend::ui::CursorShape) {},
    };
    browser.set_mountinfo(fix.mountinfo_file);
    browser.set_network_shares(nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool));
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });

    browser.open(fix.src_dir);
    browser.set_mode(nordend::views::Browser::Mode::details);
    REQUIRE(run_loop_until(fix.loop, [&] { return !browser.loading(); }));
    browser.details().folder()->select_name("big.bin");
    browser.take_selection(false);
    browser.open(fix.dav_mount);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.dav_mount &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();

    REQUIRE(run_loop_until(fix.loop, [&] { return held_call.has_value(); }));

    // Requesting quit during an active WebDAV upload warns that a temporary file may stay.
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.quit_dialog().action() == "Stop and Quit");
    CHECK(browser.quit_dialog().note() ==
          "Files already done stay where they went; an unfinished temporary file may stay on the "
          "server.");
    {
        nordend::ui::KeyEvent enter{};
        enter.keysym = XKB_KEY_Return;
        CHECK(browser.key(enter, nordend::views::Browser::Clock::now()));
        CHECK_FALSE(browser.quit_dialog().is_open());
        CHECK(quit_calls == 0);
    }

    // Cancel transfer: finishes right away, message mentions server receiving & later removal.
    browser.cancel_transfer();
    REQUIRE(run_loop_until(fix.loop, [&] { return browser.transfers_pending() == 0; }));
    REQUIRE(run_loop_until(fix.loop, [&] { return !fix.backend->cancelled_serials.empty(); }));
    CHECK(fix.backend->cancelled_serials.front() == held_call->serial);
    CHECK(fix.lazy_gvfs->pending_cleanups() == 1);
    CHECK(browser.status_bar().message().contains("still receiving"));
    CHECK(browser.status_bar().message().contains("removed"));

    // Requesting quit while background cleanup is pending opens confirmation dialog.
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(quit_calls == 0);
    // Enter cancels quit confirmation.
    nordend::ui::KeyEvent enter{};
    enter.keysym = XKB_KEY_Return;
    CHECK(browser.key(enter, nordend::views::Browser::Clock::now()));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(quit_calls == 0);

    // Re-open quit dialog, then simulate late gvfs reply after server finished writing temp file.
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    const std::filesystem::path written_temp =
        FakeGvfsBackend::write_pushed_file(*held_call, fix.dav_mount);
    REQUIRE(std::filesystem::exists(written_temp));
    fix.backend->reply_push_ok(*held_call);

    // Background cleanup removes ONLY the temp file and auto-quits the open dialog.
    REQUIRE(run_loop_until(fix.loop, [&] { return quit_calls == 1; }));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(fix.lazy_gvfs->pending_cleanups() == 0);
    CHECK_FALSE(std::filesystem::exists(written_temp));
    CHECK_FALSE(std::filesystem::exists(fix.dav_mount / "big.bin"));
    CHECK(read_file_bytes(fix.dav_mount / "keep.txt") == "do-not-delete");

    // Second cancel: confirming "Quit" in quit_dialog exits immediately without waiting.
    held_call.reset();
    browser.open(fix.src_dir);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.src_dir &&
               !browser.details().folder()->model().loading();
    }));
    browser.details().folder()->select_name("big.bin");
    browser.take_selection(false);
    browser.open(fix.dav_mount);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.dav_mount &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();
    REQUIRE(run_loop_until(fix.loop, [&] { return held_call.has_value(); }));
    browser.cancel_transfer();
    REQUIRE(run_loop_until(fix.loop, [&] { return browser.transfers_pending() == 0; }));
    REQUIRE(run_loop_until(fix.loop, [&] { return fix.lazy_gvfs->pending_cleanups() == 1; }));
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    browser.quit_dialog().confirm();
    CHECK(quit_calls == 2);
    CHECK_FALSE(browser.quit_dialog().is_open());
}

TEST_CASE("WebDAV Push: stall timeout and post-send finalize timeout trigger error and cleanup") {
    const Gvfs::Timeouts fast{
        .call = 2000ms,
        .mount = 2000ms,
        .push_stall = 120ms,
        .push_finish = 280ms,
    };
    DavPushFixture fix{fast};
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    write_file_bytes(fix.src_dir / "hung.bin", "0123456789");

    // 1. Stall timeout: no progress at all -> fails after push_stall, cleans up late reply.
    std::optional<PushCall> held;
    fix.backend->on_push = [&](PushCall call) { held = std::move(call); };
    {
        bool done = false;
        nordend::fs::TransferResult res;
        nordend::fs::TransferQueue queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        queue.set_upload_handler(shares.upload);
        queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {"hung.bin"},
            .destination = fix.dav_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }, 2000ms));
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("hung.bin"));
        CHECK(res.errors[0].contains("Server did not respond"));
        CHECK(fix.lazy_gvfs->pending_cleanups() == 1);
        REQUIRE(held.has_value());
        const std::filesystem::path temp = FakeGvfsBackend::write_pushed_file(*held, fix.dav_mount);
        fix.backend->reply_push_ok(*held);
        REQUIRE(run_loop_until(fix.loop, [&] { return fix.lazy_gvfs->pending_cleanups() == 0; }));
        CHECK_FALSE(std::filesystem::exists(temp));
    }

    // 2. Post-send finalize timeout: all bytes sent -> switches to push_finish (280ms), survives
    // past push_stall (120ms), then times out at ~280ms.
    held.reset();
    fix.backend->on_push = [&](PushCall call) {
        fix.backend->send_progress(call.sender, call.progress_obj_path, 10, 10);
        held = std::move(call);
    };
    {
        bool done = false;
        nordend::fs::TransferResult res;
        const auto start = std::chrono::steady_clock::now();
        nordend::fs::TransferQueue queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        queue.set_upload_handler(shares.upload);
        queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {"hung.bin"},
            .destination = fix.dav_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }, 2000ms));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(elapsed >= 220ms);
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("hung.bin"));
        CHECK(res.errors[0].contains("Server did not respond"));
        fix.lazy_gvfs->abandon_cleanups();
    }
}

TEST_CASE("WebDAV Push: share unmount and bus loss finish with error") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    write_file_bytes(fix.src_dir / "drop.bin", "payload");

    // 1. Unmount signal while Push is in flight ends with error.
    fix.backend->on_push = [&](PushCall) { fix.daemon->emit_unmounted(fix.dav_entry); };
    {
        bool done = false;
        nordend::fs::TransferResult res;
        nordend::fs::TransferQueue queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        queue.set_upload_handler(shares.upload);
        queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {"drop.bin"},
            .destination = fix.dav_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("drop.bin"));
    }

    // 2. Re-mount, start Push, then kill dbus-daemon -> ends immediately with error.
    fix.daemon->emit_mounted(fix.dav_entry);
    REQUIRE(
        run_loop_until(fix.loop, [&] { return fix.lazy_gvfs->client()->mounts().size() == 1; }));
    fix.backend->on_push = [&](PushCall) { fix.private_bus.kill(); };
    {
        bool done = false;
        nordend::fs::TransferResult res;
        nordend::fs::TransferQueue queue{
            fix.loop,
            [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
               const nordend::fs::TransferProgress&) {},
            [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                ans(nordend::fs::Resolution::cancel);
            },
            [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                const nordend::fs::TransferResult& r) {
                res = r;
                done = true;
            },
        };
        queue.set_upload_handler(shares.upload);
        queue.submit({
            .kind = nordend::fs::TransferKind::copy,
            .source = fix.src_dir,
            .names = {"drop.bin"},
            .destination = fix.dav_mount,
            .mount_table = fix.mountinfo_file,
            .fstab = {},
        });
        REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors[0].contains("drop.bin"));
    }
}

TEST_CASE("WebDAV Push: NotSupported before progress falls back to FUSE copy") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    write_file_bytes(fix.src_dir / "fallback.txt", "via-fuse");

    int push_attempts = 0;
    fix.backend->on_push = [&](PushCall call) {
        ++push_attempts;
        fix.backend->reply_push_error(call, kGioNotSupported, "Operation not supported");
    };

    bool done = false;
    nordend::fs::TransferResult res;
    nordend::fs::TransferQueue queue{
        fix.loop,
        [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
           const nordend::fs::TransferProgress&) {},
        [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
            ans(nordend::fs::Resolution::cancel);
        },
        [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
            const nordend::fs::TransferResult& r) {
            res = r;
            done = true;
        },
    };
    queue.set_upload_handler(shares.upload);
    queue.submit({
        .kind = nordend::fs::TransferKind::copy,
        .source = fix.src_dir,
        .names = {"fallback.txt"},
        .destination = fix.dav_mount,
        .mount_table = fix.mountinfo_file,
        .fstab = {},
    });
    REQUIRE(run_loop_until(fix.loop, [&] { return done; }));
    CHECK(push_attempts == 1);
    CHECK(res.errors.empty());
    CHECK(read_file_bytes(fix.dav_mount / "fallback.txt") == "via-fuse");
}

TEST_CASE("WebDAV Push: destroying Gvfs client in flight completes with error without UAF") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    write_file_bytes(fix.src_dir / "vanish.bin", "payload");

    bool push_arrived = false;
    fix.backend->on_push = [&](PushCall) { push_arrived = true; };

    const int raw_fd = ::open((fix.src_dir / "vanish.bin").c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(raw_fd >= 0);

    bool done = false;
    GvfsError err;
    const Gvfs::PushId id = fix.lazy_gvfs->client()->push(
        Gvfs::PushRequest{
            .mount_point = fix.dav_mount,
            .remote_path = "/.nordend-part-destroy",
            .part_path = fix.dav_mount / ".nordend-part-destroy",
            .source_fd = dbus::UniqueFd{raw_fd},
            .size = 7,
        },
        {}, [&](const GvfsError& e, bool cleanup) {
            err = e;
            CHECK_FALSE(cleanup);
            done = true;
        });
    REQUIRE(id != 0);
    REQUIRE(run_loop_until(fix.loop, [&] { return push_arrived; }));

    // Destroy LazyGvfs (and Gvfs) while Push is still pending.
    fix.lazy_gvfs.reset();
    CHECK(done);
    CHECK(err.kind == GvfsErrorKind::no_gvfs);
}

TEST_CASE("WebDAV Push: pause shows pausing after current file and pauses before next file") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    write_file_bytes(fix.src_dir / "one.bin", "first-file");
    write_file_bytes(fix.src_dir / "two.bin", "second-file");

    std::vector<PushCall> calls;
    fix.backend->on_push = [&](PushCall call) { calls.push_back(std::move(call)); };

    nordend::fs::DirectoryWatcher watcher{fix.loop};
    nordend::views::Browser browser{
        fix.loop, fix.pool,
        watcher,  nordend::fs::MimeDatabase::load(),
        [] {},    [](nordend::ui::CursorShape) {},
    };
    browser.set_mountinfo(fix.mountinfo_file);
    browser.set_network_shares(nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool));

    // Use single copier thread via TransferQueue directly? Browser uses default threads, so copy
    // two separate transfers queued one after another (or verify pausing text during active Push).
    browser.open(fix.src_dir);
    browser.set_mode(nordend::views::Browser::Mode::details);
    REQUIRE(run_loop_until(fix.loop, [&] { return !browser.loading(); }));
    browser.details().folder()->select_name("one.bin");
    browser.take_selection(false);
    browser.open(fix.dav_mount);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.dav_mount &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();
    REQUIRE(run_loop_until(fix.loop, [&] { return calls.size() == 1; }));

    // Queue a second copy while the first is uploading.
    browser.open(fix.src_dir);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.src_dir &&
               !browser.details().folder()->model().loading();
    }));
    browser.details().folder()->select_name("two.bin");
    browser.take_selection(false);
    browser.open(fix.dav_mount);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.dav_mount &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();

    // Wait for uploading flag to reach Browser, then pause: must NOT pretend it is already paused.
    REQUIRE(run_loop_until(fix.loop, [&] {
        browser.toggle_pause_transfer();
        const auto st = browser.status_bar().transfer();
        const bool ok = st.has_value() && st->text.contains("Pausing after current file");
        if (!ok) {
            browser.toggle_pause_transfer();
        }
        return ok;
    }));
    const auto status = browser.status_bar().transfer();
    REQUIRE(status.has_value());
    if (status) {
        CHECK(status->text.contains("Pausing after current file"));
    }

    // Finish the first file: the second transfer stays paused until resumed.
    FakeGvfsBackend::write_pushed_file(calls.front(), fix.dav_mount);
    fix.backend->reply_push_ok(calls.front());
    REQUIRE(run_loop_until(fix.loop, [&] { return browser.transfers_pending() == 1; }));
    run_loop_for(fix.loop, 100ms);
    CHECK(calls.size() == 1);
    const auto paused_status = browser.status_bar().transfer();
    REQUIRE(paused_status.has_value());
    if (paused_status) {
        CHECK(paused_status->text.starts_with("Paused"));
    }

    // Resume: second file uploads and finishes.
    browser.toggle_pause_transfer();
    REQUIRE(run_loop_until(fix.loop, [&] { return calls.size() == 2; }));
    FakeGvfsBackend::write_pushed_file(calls.back(), fix.dav_mount);
    fix.backend->reply_push_ok(calls.back());
    REQUIRE(run_loop_until(fix.loop, [&] { return browser.transfers_pending() == 0; }));
    CHECK(read_file_bytes(fix.dav_mount / "one.bin") == "first-file");
    CHECK(read_file_bytes(fix.dav_mount / "two.bin") == "second-file");
}

namespace {

struct ReviewCopy {
    bool done{false};
    nordend::fs::TransferResult result;
    nordend::fs::TransferQueue queue;

    ReviewCopy(DavPushFixture& fix, const nordend::fs::TransferCallbacks::Upload& upload,
               const std::string& name)
        : queue{fix.loop,
                [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                   const nordend::fs::TransferProgress&) {},
                [](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> ans) {
                    ans(nordend::fs::Resolution::cancel);
                },
                [this](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
                       const nordend::fs::TransferResult& r) {
                    result = r;
                    done = true;
                }} {
        queue.set_upload_handler(upload);
        queue.submit({.kind = nordend::fs::TransferKind::copy,
                      .source = fix.src_dir,
                      .names = {name},
                      .destination = fix.dav_mount,
                      .mount_table = fix.mountinfo_file,
                      .fstab = {}});
    }
};

}  // namespace

TEST_CASE("WebDAV Push: a cancelled upload still arriving does not touch the next copy") {
    DavPushFixture fix;
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    write_file_bytes(fix.src_dir / "first.bin", "AAAAAAAAAA");
    write_file_bytes(fix.src_dir / "second.bin", "BBBBBBBBBB");
    std::vector<PushCall> calls;
    fix.backend->on_push = [&](PushCall call) { calls.push_back(std::move(call)); };

    ReviewCopy first{fix, shares.upload, "first.bin"};
    REQUIRE(run_loop_until(fix.loop, [&] { return calls.size() == 1; }));
    first.queue.cancel();
    REQUIRE(run_loop_until(fix.loop,
                           [&] { return first.done && fix.lazy_gvfs->pending_cleanups() == 1; }));

    ReviewCopy second{fix, shares.upload, "second.bin"};
    REQUIRE(run_loop_until(fix.loop, [&] { return calls.size() == 2; }));
    CHECK(calls[0].remote_path != calls[1].remote_path);
    // Random 64-bit hex suffix: "/.nordend-part-" + 16 hex characters.
    for (const PushCall& call : calls) {
        REQUIRE(call.remote_path.starts_with("/.nordend-part-"));
        const std::string_view suffix = std::string_view{call.remote_path}.substr(15);
        CHECK(suffix.size() == 16);
        CHECK(std::ranges::all_of(
            suffix, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); }));
    }

    SUBCASE("the late file lands over the new one") {
        FakeGvfsBackend::write_pushed_file(calls[1], fix.dav_mount);
        FakeGvfsBackend::write_pushed_file(calls[0], fix.dav_mount);
        fix.backend->reply_push_ok(calls[1]);
        REQUIRE(run_loop_until(fix.loop, [&] { return second.done; }));
    }
    SUBCASE("the late cleanup runs once the new one has landed") {
        FakeGvfsBackend::write_pushed_file(calls[0], fix.dav_mount);
        FakeGvfsBackend::write_pushed_file(calls[1], fix.dav_mount);
        fix.backend->reply_push_ok(calls[0]);
        REQUIRE(run_loop_until(fix.loop, [&] { return fix.lazy_gvfs->pending_cleanups() == 0; }));
        fix.backend->reply_push_ok(calls[1]);
        REQUIRE(run_loop_until(fix.loop, [&] { return second.done; }));
    }
    CAPTURE(second.result.errors.size());
    CHECK(second.result.errors.empty());
    REQUIRE(std::filesystem::exists(fix.dav_mount / "second.bin"));
    CHECK(read_file_bytes(fix.dav_mount / "second.bin") == "BBBBBBBBBB");
}

TEST_CASE("WebDAV Push: an upload sent again after 100% is not timed out while it moves") {
    DavPushFixture fix{
        {.call = 2000ms, .mount = 2000ms, .push_stall = 400ms, .push_finish = 500ms}};
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool);
    write_file_bytes(fix.src_dir / "again.bin", "0123456789");
    std::optional<PushCall> held;
    std::uint64_t sent = 0;
    fix.backend->on_push = [&](PushCall call) {
        fix.backend->send_progress(call.sender, call.progress_obj_path, 10, 10);
        held = std::move(call);
    };
    ReviewCopy copy{fix, shares.upload, "again.bin"};
    REQUIRE(run_loop_until(fix.loop, [&] { return held.has_value(); }));
    // A 401 after the whole body: libsoup sends it again from zero.
    const auto tick = fix.loop.add_timer(100ms, 100ms, [&] {
        if (sent < 9) {
            fix.backend->send_progress(held->sender, held->progress_obj_path, ++sent, 10);
        } else if (sent == 9) {
            ++sent;
            FakeGvfsBackend::write_pushed_file(*held, fix.dav_mount);
            fix.backend->reply_push_ok(*held);
        }
    });
    REQUIRE(run_loop_until(fix.loop, [&] { return copy.done; }, 4000ms));
    fix.loop.remove(tick);
    CAPTURE(sent);
    CHECK(copy.result.errors.empty());
}

TEST_CASE("WebDAV Push: pending cleanup after timeout does not block disconnecting the share") {
    const Gvfs::Timeouts fast{
        .call = 2000ms,
        .mount = 2000ms,
        .push_stall = 120ms,
        .push_finish = 280ms,
    };
    DavPushFixture fix{fast};
    if (!fix.ready()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    fix.ensure_connected();
    write_file_bytes(fix.src_dir / "stalled.bin", "payload-for-stall");

    std::optional<PushCall> held;
    fix.backend->on_push = [&](PushCall call) { held = std::move(call); };

    nordend::fs::DirectoryWatcher watcher{fix.loop};
    nordend::views::Browser browser{
        fix.loop, fix.pool,
        watcher,  nordend::fs::MimeDatabase::load(),
        [] {},    [](nordend::ui::CursorShape) {},
    };
    browser.set_mountinfo(fix.mountinfo_file);
    browser.set_network_shares(nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool));

    nordend::fs::Place dav_place;
    dav_place.section = nordend::fs::Place::Section::network;
    dav_place.label = "Cloud";
    dav_place.path = fix.dav_mount;
    dav_place.disk.mounted = true;
    dav_place.network.uri = "davs://cloud.example/dav";
    dav_place.network.mounted = true;
    dav_place.network.mount_point = fix.dav_mount;
    dav_place.network.dbus_id = fix.dav_entry.dbus_id;
    dav_place.network.object_path = fix.dav_entry.object_path;
    browser.set_places({dav_place});

    browser.open(fix.src_dir);
    browser.set_mode(nordend::views::Browser::Mode::details);
    REQUIRE(run_loop_until(fix.loop, [&] { return !browser.loading(); }));
    browser.details().folder()->select_name("stalled.bin");
    browser.take_selection(false);
    browser.open(fix.dav_mount);
    REQUIRE(run_loop_until(fix.loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == fix.dav_mount &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();

    REQUIRE(run_loop_until(fix.loop, [&] { return held.has_value(); }));
    REQUIRE(run_loop_until(fix.loop, [&] { return browser.transfers_pending() == 0; }, 2000ms));
    CHECK(fix.lazy_gvfs->pending_cleanups() == 1);

    // Background cleanup alone must not block disconnecting the share.
    browser.unmount_network_place(dav_place);
    CHECK_FALSE(browser.status_bar().message().contains("cannot be disconnected"));
    REQUIRE(run_loop_until(fix.loop, [&] { return fix.backend->unmount_calls == 1; }));

    // Once the share disappears, the waiting cleanup ends too.
    fix.daemon->emit_unmounted(fix.dav_entry);
    REQUIRE(run_loop_until(fix.loop, [&] { return fix.lazy_gvfs->pending_cleanups() == 0; }));
}

namespace {

using nordend::platform::disconnect_session_shares;
using nordend::platform::is_disconnectable_share_type;
using nordend::platform::SessionShare;
using nordend::platform::ShareSession;

GvfsMountSpec make_mtp_spec(std::string_view host) {
    GvfsMountSpec spec;
    spec.mount_prefix = "/";
    spec.items.emplace_back("host", std::string{host});
    spec.items.emplace_back("type", "mtp");
    std::ranges::sort(spec.items, {}, &std::pair<std::string, std::string>::first);
    return spec;
}

std::size_t run_disconnect_on_loop(EventLoop& loop, std::span<const SessionShare> shares,
                                   const dbus::Address& addr,
                                   const std::filesystem::path& gvfs_root,
                                   std::chrono::milliseconds timeout = 2000ms) {
    bool finished = false;
    std::size_t count = 0;
    std::vector<SessionShare> copy(shares.begin(), shares.end());
    std::thread worker{[&, copy = std::move(copy)] {
        count = disconnect_session_shares(copy, timeout, &addr, gvfs_root);
        loop.post([&] { finished = true; });
    }};
    REQUIRE(run_loop_until(loop, [&] { return finished; }, timeout + 3000ms));
    worker.join();
    return count;
}

}  // namespace

TEST_CASE("disconnect on quit: own share disconnects, external share and phone stay") {
    TempDir runtime;
    const std::filesystem::path sock = runtime.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = runtime.path / "gvfs";
    const std::filesystem::path own_mp = gvfs_root / "smb-share:server=nas,share=own";
    const std::filesystem::path ext_mp = gvfs_root / "smb-share:server=nas,share=ext";
    const std::filesystem::path mtp_mp = gvfs_root / "mtp:host=Phone_123";
    std::filesystem::create_directories(own_mp);
    std::filesystem::create_directories(ext_mp);
    std::filesystem::create_directories(mtp_mp);

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr};

    WireMountEntry ext_entry;
    ext_entry.dbus_id = backend.unique_name();
    ext_entry.object_path = "/org/gtk/vfs/mount/ext";
    ext_entry.display_name = "ext on nas";
    ext_entry.fuse_mountpoint = ext_mp.string();
    ext_entry.spec = make_smb_spec("nas", "ext");
    daemon.mounts.push_back(ext_entry);

    WireMountEntry own_entry;
    own_entry.dbus_id = backend.unique_name();
    own_entry.object_path = "/org/gtk/vfs/mount/own";
    own_entry.display_name = "own on nas";
    own_entry.fuse_mountpoint = own_mp.string();
    own_entry.spec = make_smb_spec("nas", "own");

    WireMountEntry mtp_entry;
    mtp_entry.dbus_id = backend.unique_name();
    mtp_entry.object_path = "/org/gtk/vfs/mount/mtp";
    mtp_entry.display_name = "Phone";
    mtp_entry.fuse_mountpoint = mtp_mp.string();
    mtp_entry.spec = make_mtp_spec("Phone_123");

    daemon.on_mount_location = [&](const MountLocationCall& call) {
        if (call.spec.type() == "mtp") {
            daemon.emit_mounted(mtp_entry);
            daemon.reply_mount_ok(call);
        } else if (call.spec.get("share") == "ext") {
            daemon.reply_mount_error(call, kGioAlreadyMounted, "Location is already mounted");
        } else {
            daemon.emit_mounted(own_entry);
            daemon.reply_mount_ok(call);
        }
    };

    ShareSession session{runtime.path, true};
    REQUIRE(session.holds_window_lock());
    nordend::platform::LazyGvfs lazy{loop, [] {}, bus_addr, gvfs_root};
    auto shares = nordend::app::make_network_shares(lazy, nullptr, &session);

    auto do_mount = [&](std::string_view uri) {
        bool done = false;
        nordend::views::NetworkShares::Error err;
        shares.mount(uri, {}, [&](const std::filesystem::path&, const auto& e) {
            err = e;
            done = true;
        });
        REQUIRE(run_loop_until(loop, [&] { return done; }));
        CHECK(err.kind == nordend::views::NetworkShares::ErrorKind::none);
    };
    do_mount("smb://nas/own");
    do_mount("smb://nas/ext");
    do_mount("mtp://Phone_123/");

    const std::vector<SessionShare> to_disconnect = session.take_for_quit();
    REQUIRE(to_disconnect.size() == 1);
    CHECK(to_disconnect.front().object_path == own_entry.object_path);

    const std::size_t unmounted = run_disconnect_on_loop(loop, to_disconnect, bus_addr, gvfs_root);
    CHECK(unmounted == 1);
    CHECK(backend.unmounted_paths == std::vector<std::string>{own_entry.object_path});
    CHECK(backend.last_unmount_flags == 0);
}

TEST_CASE("disconnect on quit: two windows in both close orders and window crash") {
    TempDir runtime;
    const std::filesystem::path sock = runtime.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = runtime.path / "gvfs";
    const std::filesystem::path mp = gvfs_root / "smb-share:server=nas,share=shared";
    std::filesystem::create_directories(mp);

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr};

    WireMountEntry entry;
    entry.dbus_id = backend.unique_name();
    entry.object_path = "/org/gtk/vfs/mount/shared";
    entry.fuse_mountpoint = mp.string();
    entry.spec = make_smb_spec("nas", "shared");
    daemon.mounts.push_back(entry);

    GvfsMount mount;
    mount.dbus_id = entry.dbus_id;
    mount.object_path = entry.object_path;
    mount.fuse_mountpoint = mp;
    mount.spec = entry.spec;

    SUBCASE("window A mounts and closes first; window B closes last and disconnects") {
        ShareSession win_a{runtime.path, true};
        ShareSession win_b{runtime.path, true};
        win_a.record_mount(mount);

        CHECK(win_a.take_for_quit().empty());
        CHECK(backend.unmount_calls == 0);

        const std::vector<SessionShare> from_b = win_b.take_for_quit();
        REQUIRE(from_b.size() == 1);
        CHECK(run_disconnect_on_loop(loop, from_b, bus_addr, gvfs_root) == 1);
        CHECK(backend.unmount_calls == 1);
    }

    SUBCASE("window A mounts, window B closes first; window A closes last and disconnects") {
        ShareSession win_a{runtime.path, true};
        ShareSession win_b{runtime.path, true};
        win_a.record_mount(mount);

        CHECK(win_b.take_for_quit().empty());
        CHECK(backend.unmount_calls == 0);

        const std::vector<SessionShare> from_a = win_a.take_for_quit();
        REQUIRE(from_a.size() == 1);
        CHECK(run_disconnect_on_loop(loop, from_a, bus_addr, gvfs_root) == 1);
        CHECK(backend.unmount_calls == 1);
    }

    SUBCASE("window A crashes: kernel releases flock and window B disconnects on quit") {
        ShareSession win_b{runtime.path, true};
        REQUIRE(win_b.holds_window_lock());

        int ready_pipe[2]{-1, -1};
        REQUIRE(::pipe(ready_pipe) == 0);
        const pid_t child = ::fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            ::close(ready_pipe[0]);
            ShareSession win_a{runtime.path, true};
            win_a.record_mount(mount);
            const char ok = '1';
            const ssize_t wrote = ::write(ready_pipe[1], &ok, 1);
            ::close(ready_pipe[1]);
            ::_exit(wrote == 1 ? 1 : 2);  // sudden exit without take_for_quit()
        }
        ::close(ready_pipe[1]);
        char byte = 0;
        REQUIRE(::read(ready_pipe[0], &byte, 1) == 1);
        ::close(ready_pipe[0]);
        int status = 0;
        REQUIRE(::waitpid(child, &status, 0) == child);

        const std::vector<SessionShare> from_b = win_b.take_for_quit();
        REQUIRE(from_b.size() == 1);
        CHECK(run_disconnect_on_loop(loop, from_b, bus_addr, gvfs_root) == 1);
        CHECK(backend.unmount_calls == 1);
    }

    SUBCASE(
        "new window while last window closes retries shared lock later without delaying start") {
        const std::filesystem::path lock_path = runtime.path / "nordend" / "windows.lock";
        std::filesystem::create_directories(lock_path.parent_path());

        // Order 1: B starts during exclusive lock, acquires lock when it mounts S, then B quits.
        {
            const dbus::UniqueFd holder{
                ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600)};
            REQUIRE(holder.valid());
            REQUIRE(::flock(holder.get(), LOCK_EX | LOCK_NB) == 0);

            const auto start = std::chrono::steady_clock::now();
            ShareSession win_b{runtime.path, true};
            const auto startup_ms = std::chrono::steady_clock::now() - start;
            CHECK_FALSE(win_b.holds_window_lock());
            CHECK(startup_ms < 50ms);

            std::thread releaser{[&] {
                std::this_thread::sleep_for(30ms);
                REQUIRE(::flock(holder.get(), LOCK_UN) == 0);
            }};
            win_b.record_mount(mount);
            releaser.join();
            CHECK(win_b.holds_window_lock());

            const std::vector<SessionShare> from_b = win_b.take_for_quit();
            REQUIRE(from_b.size() == 1);
            CHECK(from_b.front().object_path == mount.object_path);
        }

        // Order 2: B starts during exclusive lock, acquires lock on share use; C mounts and closes
        // first (kept mounted because B now holds shared lock), then B closes last and disconnects.
        {
            const dbus::UniqueFd holder{
                ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600)};
            REQUIRE(holder.valid());
            REQUIRE(::flock(holder.get(), LOCK_EX | LOCK_NB) == 0);

            ShareSession win_b{runtime.path, true};
            CHECK_FALSE(win_b.holds_window_lock());

            std::thread releaser{[&] {
                std::this_thread::sleep_for(30ms);
                REQUIRE(::flock(holder.get(), LOCK_UN) == 0);
            }};
            const std::array<std::filesystem::path, 1> unrelated{runtime.path / "local.txt"};
            win_b.keep_for_paths(unrelated);
            releaser.join();
            CHECK(win_b.holds_window_lock());

            ShareSession win_c{runtime.path, true};
            win_c.record_mount(mount);
            CHECK(win_c.take_for_quit().empty());

            const std::vector<SessionShare> from_b = win_b.take_for_quit();
            REQUIRE(from_b.size() == 1);
            CHECK(from_b.front().object_path == mount.object_path);
        }
    }
}

TEST_CASE("disconnect on quit: portal, opened file, symlink, clipboard, failed keep, cleanup") {
    TempDir runtime;
    const std::filesystem::path gvfs_root = runtime.path / "gvfs";
    const std::filesystem::path mp1 = gvfs_root / "smb-share:server=nas,share=one";
    const std::filesystem::path mp2 = gvfs_root / "smb-share:server=nas,share=two";
    const std::filesystem::path mp1_sib = gvfs_root / "smb-share:server=nas,share=one_extra";
    std::filesystem::create_directories(mp1);
    std::filesystem::create_directories(mp2);
    std::filesystem::create_directories(mp1_sib);
    write_file_bytes(mp1 / "doc.txt", "hello");

    const std::filesystem::path mountinfo = runtime.path / "mountinfo";
    write_file_bytes(mountinfo,
                     "10 1 0:40 / / rw - ext4 /dev/sda1 rw\n"
                     "11 10 0:41 / " +
                         gvfs_root.string() + " rw - fuse.gvfsd-fuse gvfsd-fuse rw\n");

    GvfsMount m1;
    m1.dbus_id = ":1.42";
    m1.object_path = "/org/gtk/vfs/mount/1";
    m1.fuse_mountpoint = mp1;
    m1.spec = make_smb_spec("nas", "one");

    GvfsMount m2;
    m2.dbus_id = ":1.42";
    m2.object_path = "/org/gtk/vfs/mount/2";
    m2.fuse_mountpoint = mp2;
    m2.spec = make_smb_spec("nas", "two");

    SUBCASE("portal never disconnects and keeps share when picking a file on it") {
        ShareSession portal_alone{runtime.path, /*hold_window_lock=*/false, mountinfo};
        CHECK_FALSE(portal_alone.holds_window_lock());
        CHECK(portal_alone.take_for_quit().empty());

        ShareSession win{runtime.path, true, mountinfo};
        win.record_mount(m1);
        win.record_mount(m2);
        const std::array<std::filesystem::path, 1> picked{mp1 / "doc.txt"};
        portal_alone.keep_for_paths(picked);

        const std::vector<SessionShare> rest = win.take_for_quit();
        REQUIRE(rest.size() == 1);
        CHECK(rest.front().object_path == m2.object_path);
    }

    SUBCASE("file opened in another program keeps only that share (component-wise match)") {
        ShareSession win{runtime.path, true, mountinfo};
        win.record_mount(m1);
        win.record_mount(m2);
        // Sibling prefix must not match mp1.
        const std::array<std::filesystem::path, 1> sibling{mp1_sib / "other.txt"};
        win.keep_for_paths(sibling);
        const std::array<std::filesystem::path, 1> opened{mp2 / "photo.jpg"};
        win.keep_for_paths(opened);

        const std::vector<SessionShare> rest = win.take_for_quit();
        REQUIRE(rest.size() == 1);
        CHECK(rest.front().object_path == m1.object_path);
    }

    SUBCASE(
        "local symlink pointing into share keeps that share via mountinfo without touching it") {
        const std::filesystem::path link_dir = runtime.path / "nc";
        std::filesystem::create_directory_symlink(mp1, link_dir);

        ShareSession win{runtime.path, true, mountinfo};
        win.record_mount(m1);
        win.record_mount(m2);
        // File inside nonexistent subpath under the FUSE mount: resolved without lstat inside gvfs.
        const std::array<std::filesystem::path, 1> via_link{link_dir / "nested" / "report.odt"};
        win.keep_for_paths(via_link);

        const std::vector<SessionShare> rest = win.take_for_quit();
        REQUIRE(rest.size() == 1);
        CHECK(rest.front().object_path == m2.object_path);
    }

    SUBCASE("failed keep write prevents disconnecting any share on quit") {
        ShareSession win{runtime.path, true, mountinfo};
        win.record_mount(m1);
        win.record_mount(m2);

        const std::filesystem::path ledger = runtime.path / "nordend" / "session-shares";
        const dbus::UniqueFd blocker{::open(ledger.c_str(), O_RDWR | O_CLOEXEC)};
        REQUIRE(blocker.valid());
        REQUIRE(::flock(blocker.get(), LOCK_EX | LOCK_NB) == 0);

        // keep_for_paths cannot acquire the ledger lock, so it remembers the failure in-process.
        const std::array<std::filesystem::path, 1> opened{mp1 / "doc.txt"};
        win.keep_for_paths(opened);

        REQUIRE(::flock(blocker.get(), LOCK_UN) == 0);
        CHECK(win.take_for_quit().empty());
    }

    SUBCASE("clipboard keeps share while files are copied, releases when clipboard is replaced") {
        EventLoop loop;
        nordend::core::WorkerPool pool{loop, 2};
        nordend::fs::DirectoryWatcher watcher{loop};
        nordend::views::Browser browser{loop,    pool,
                                        watcher, nordend::fs::MimeDatabase::load(),
                                        [] {},   [](nordend::ui::CursorShape) {}};
        browser.open(mp1);
        browser.set_mode(nordend::views::Browser::Mode::details);
        REQUIRE(run_loop_until(loop, [&] {
            return browser.details().folder() && browser.details().folder()->path() == mp1 &&
                   !browser.details().folder()->model().loading();
        }));
        browser.details().folder()->select_name("doc.txt");
        browser.take_selection(false);
        CHECK(browser.clipboard_paths() == std::vector<std::filesystem::path>{mp1 / "doc.txt"});

        {
            ShareSession win{runtime.path, true, mountinfo};
            win.record_mount(m1);
            win.record_mount(m2);
            win.keep_for_paths(browser.clipboard_paths());
            const std::vector<SessionShare> rest = win.take_for_quit();
            REQUIRE(rest.size() == 1);
            CHECK(rest.front().object_path == m2.object_path);
        }

        // Another app replaces the clipboard: share can now disconnect.
        browser.clipboard_lost();
        CHECK(browser.clipboard_paths().empty());
        {
            ShareSession win{runtime.path, true, mountinfo};
            win.record_mount(m1);
            win.keep_for_paths(browser.clipboard_paths());
            CHECK(win.take_for_quit().size() == 1);
        }
    }

    SUBCASE("unfinished cleanup marked keep on abandon_cleanups") {
        const Gvfs::Timeouts fast{
            .call = 2000ms, .mount = 2000ms, .push_stall = 120ms, .push_finish = 250ms};
        DavPushFixture fix{fast};
        if (!fix.ready()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        fix.ensure_connected();
        write_file_bytes(fix.src_dir / "part.bin", "payload");

        ShareSession win{runtime.path, true, fix.mountinfo_file};
        GvfsMount dav_mount;
        dav_mount.dbus_id = fix.dav_entry.dbus_id;
        dav_mount.object_path = fix.dav_entry.object_path;
        dav_mount.fuse_mountpoint = fix.dav_mount;
        dav_mount.spec = fix.dav_entry.spec;
        win.record_mount(dav_mount);

        auto shares = nordend::app::make_network_shares(*fix.lazy_gvfs, &fix.pool, &win);
        std::optional<PushCall> held;
        fix.backend->on_push = [&](PushCall call) { held = std::move(call); };
        ReviewCopy copy{fix, shares.upload, "part.bin"};
        REQUIRE(run_loop_until(fix.loop, [&] { return held.has_value(); }));
        copy.queue.cancel_all();
        REQUIRE(run_loop_until(fix.loop, [&] { return copy.done; }));
        REQUIRE(fix.lazy_gvfs->pending_cleanups() == 1);

        shares.abandon_cleanups();
        CHECK(win.take_for_quit().empty());
    }
}

TEST_CASE("disconnect on quit: busy, hanging gvfsd timeout, config off, stale entry, symlinks") {
    TempDir runtime;
    const std::filesystem::path sock = runtime.path / "bus";
    const PrivateBus bus{sock};
    if (!bus.running()) {
        MESSAGE("no dbus-daemon: skipped");
        return;
    }
    const dbus::Address bus_addr{dbus::AddressKind::unix_path, sock.string(), {}};
    const std::filesystem::path gvfs_root = runtime.path / "gvfs";
    const std::filesystem::path mp = gvfs_root / "smb-share:server=nas,share=media";
    std::filesystem::create_directories(mp);

    EventLoop loop;
    FakeGvfsDaemon daemon{loop, bus_addr};
    FakeGvfsBackend backend{loop, bus_addr};

    WireMountEntry entry;
    entry.dbus_id = backend.unique_name();
    entry.object_path = "/org/gtk/vfs/mount/1";
    entry.fuse_mountpoint = mp.string();
    entry.spec = make_smb_spec("nas", "media");
    daemon.mounts.push_back(entry);

    const SessionShare target{
        .dbus_id = entry.dbus_id, .object_path = entry.object_path, .mount_point = mp};

    SUBCASE("busy error leaves share mounted without forcing") {
        backend.unmount_error_name = kGioBusy;
        backend.unmount_error_message = "File system is busy";
        const std::array<SessionShare, 1> list{target};
        CHECK(run_disconnect_on_loop(loop, list, bus_addr, gvfs_root) == 0);
        CHECK(backend.unmount_calls == 2);
        CHECK(backend.last_unmount_flags == 0);
    }

    SUBCASE("a share busy for a moment is disconnected the second time") {
        backend.unmount_error_name = kGioBusy;
        backend.unmount_errors_left = 1;
        const std::array<SessionShare, 1> list{target};
        CHECK(run_disconnect_on_loop(loop, list, bus_addr, gvfs_root) == 1);
        CHECK(backend.unmount_calls == 2);
        CHECK(backend.last_unmount_flags == 0);
    }

    SUBCASE("hanging gvfsd hits timeout without blocking") {
        backend.hang_unmount = true;
        const std::array<SessionShare, 1> list{target};
        const auto start = std::chrono::steady_clock::now();
        CHECK(run_disconnect_on_loop(loop, list, bus_addr, gvfs_root, 200ms) == 0);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(elapsed >= 150ms);
        CHECK(elapsed < 1500ms);
        CHECK(backend.unmount_calls == 1);
    }

    SUBCASE("empty list or disabled setting never contacts gvfs") {
        CHECK(disconnect_session_shares({}, 200ms, &bus_addr, gvfs_root) == 0);
        CHECK(daemon.list_mounts_calls == 0);
    }

    SUBCASE("stale entry after gvfsd restart does not unmount new mount") {
        const std::array<SessionShare, 2> stale{
            SessionShare{
                .dbus_id = ":1.999999", .object_path = entry.object_path, .mount_point = mp},
            SessionShare{.dbus_id = entry.dbus_id,
                         .object_path = "/org/gtk/vfs/mount/old",
                         .mount_point = mp},
        };
        CHECK(run_disconnect_on_loop(loop, stale, bus_addr, gvfs_root) == 0);
        CHECK(backend.unmount_calls == 0);
    }

    SUBCASE("substituted symlinks are refused and untrusted ledger lines are ignored") {
        TempDir victim_dir;
        const std::filesystem::path victim = victim_dir.path / "victim.txt";
        write_file_bytes(victim, "untouched");

        // Symlink in place of runtime/nordend directory.
        TempDir link_rt;
        std::filesystem::create_directory_symlink(victim_dir.path, link_rt.path / "nordend");
        {
            ShareSession bad_dir{link_rt.path, true};
            CHECK_FALSE(bad_dir.holds_window_lock());
        }

        // Symlink in place of session-shares and windows.lock.
        TempDir file_rt;
        std::filesystem::create_directories(file_rt.path / "nordend");
        std::filesystem::create_symlink(victim, file_rt.path / "nordend" / "windows.lock");
        std::filesystem::create_symlink(victim, file_rt.path / "nordend" / "session-shares");
        {
            ShareSession bad_files{file_rt.path, true};
            CHECK_FALSE(bad_files.holds_window_lock());
            GvfsMount mount;
            mount.dbus_id = entry.dbus_id;
            mount.object_path = entry.object_path;
            mount.fuse_mountpoint = mp;
            mount.spec = entry.spec;
            bad_files.record_mount(mount);
            CHECK(bad_files.take_for_quit().empty());
        }
        CHECK(read_file_bytes(victim) == "untouched");

        // Untrusted ledger content: garbage ignored, valid entry parsed, mode 0600 enforced.
        TempDir clean_rt;
        ShareSession ok_session{clean_rt.path, true};
        REQUIRE(ok_session.holds_window_lock());
        const std::filesystem::path ledger = clean_rt.path / "nordend" / "session-shares";
        write_file_bytes(ledger,
                         "garbage line\n"
                         "v1\town\tnot valid bus\t/org/gtk/vfs/mount/1\t/tmp\n"
                         "v1\town\t:1.10\tnot_an_object\t/tmp\n"
                         "v1\town\t:1.10\t/org/gtk/vfs/mount/1\t/tmp/../escape\n"
                         "v1\tinvalid\t:1.10\t/org/gtk/vfs/mount/1\t/tmp\n"
                         "v1\town\t" +
                             entry.dbus_id + "\t" + entry.object_path + "\t" + mp.string() + "\n");
        REQUIRE(::chmod(ledger.c_str(), 0644) == 0);

        const std::vector<SessionShare> taken = ok_session.take_for_quit();
        REQUIRE(taken.size() == 1);
        CHECK(taken.front().dbus_id == entry.dbus_id);
        CHECK(taken.front().object_path == entry.object_path);
        struct stat st{};
        REQUIRE(::stat(ledger.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777U) == 0600U);
    }
}
