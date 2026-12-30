#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "draw_helpers.hpp"
#include "network_shares.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/transfer.hpp"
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
#include "nordend/platform/usb_devices.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/thumbnails.hpp"
#include "private_bus.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
namespace fs = std::filesystem;
using nordend::app::make_network_shares;
using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::fs::Place;
using nordend::fs::TransferCallbacks;
using nordend::fs::TransferKind;
using nordend::fs::TransferProgress;
using nordend::fs::TransferResult;
using nordend::platform::classify_usb_probe_errno;
using nordend::platform::DbusLoop;
using nordend::platform::escape_usb_serial;
using nordend::platform::Gvfs;
using nordend::platform::GvfsMountSpec;
using nordend::platform::is_usb_device_uevent;
using nordend::platform::LazyGvfs;
using nordend::platform::mounted_usb_devices;
using nordend::platform::parse_gvfs_uri;
using nordend::platform::parse_udev_usb_device;
using nordend::platform::probe_usb_device;
using nordend::platform::scan_udev_usb_devices;
using nordend::platform::usb_device_rdev;
using nordend::platform::UsbDevice;
using nordend::platform::UsbDevices;
using nordend::platform::UsbPresence;
using nordend::platform::with_usb_devices;
using nordend::test::PrivateBus;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::Folder;

namespace {

constexpr std::string_view kGvfsDaemonName = "org.gtk.vfs.Daemon";
constexpr std::string_view kMountTrackerPath = "/org/gtk/vfs/mounttracker";
constexpr std::string_view kMountTrackerIface = "org.gtk.vfs.MountTracker";
constexpr std::string_view kMountIface = "org.gtk.vfs.Mount";

constexpr std::string_view kGioFailed =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code0";
constexpr std::string_view kGioNotMounted =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code16";
constexpr std::string_view kGioBusy =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code26";
constexpr std::string_view kGioConnRefused =
    "org.gtk.GDBus.UnmappedGError.Quark._g_2dio_2derror_2dquark.Code39";

const std::shared_ptr<const MimeDatabase>& mime() {
    static const std::shared_ptr<const MimeDatabase> kDatabase = MimeDatabase::load();
    return kDatabase;
}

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

void run_for(EventLoop& loop, std::chrono::milliseconds duration) {
    const auto stop = loop.add_timer(duration, 0ms, [&] { loop.quit(0); });
    loop.run();
    loop.remove(stop);
}

void write_text(const fs::path& file, std::string_view text) {
    std::ofstream out{file, std::ios::binary | std::ios::trunc};
    REQUIRE(out.good());
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(out.good());
}

std::string read_text(const fs::path& file) {
    std::ifstream in{file, std::ios::binary};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

fs::path write_mountinfo(const fs::path& dir, const fs::path& mount_point, std::string_view type) {
    struct stat info{};
    REQUIRE(::stat(mount_point.c_str(), &info) == 0);
    const fs::path table = dir / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - {} source rw\n", major(info.st_dev),
                                        minor(info.st_dev), fs::canonical(mount_point).string(),
                                        type);
    return table;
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
    std::string display_name{"Pixel 8"};
    std::string stable_name{"mtp:host=Google_Pixel_8_1234"};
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
    REQUIRE(w.string("phone").has_value());
    REQUIRE(w.string("phone-symbolic").has_value());
    REQUIRE(w.string("utf-8").has_value());
    REQUIRE(w.boolean(true).has_value());
    REQUIRE(w.bytes(nul_bytes(m.fuse_mountpoint)).has_value());
    write_spec(w, m.spec);
    REQUIRE(w.bytes(nul_bytes("/")).has_value());
    REQUIRE(w.close().has_value());
}

GvfsMountSpec device_spec(std::string_view type, std::string_view host) {
    GvfsMountSpec spec;
    spec.mount_prefix = "/";
    spec.set("type", std::string{type});
    spec.set("host", std::string{host});
    return spec;
}

struct PhoneGvfsd {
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
    int mount_calls{0};
    int unmount_calls{0};
    bool hang_unmount{false};
    std::string unmount_error_name;
    std::string unmount_error_msg;
    std::function<void(MountCall)> on_mount;

    PhoneGvfsd(EventLoop& loop, const dbus::Address& addr) {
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
        bus = std::make_unique<DbusLoop>(loop, *conn, "phone-gvfsd");
    }

    ~PhoneGvfsd() {
        bus.reset();
        conn.reset();
    }

    PhoneGvfsd(const PhoneGvfsd&) = delete;
    PhoneGvfsd& operator=(const PhoneGvfsd&) = delete;

    [[nodiscard]] std::string unique_name() const { return std::string{conn->unique_name()}; }

    void reply_ok(const MountCall& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void reply_error(const MountCall& call, std::string_view name, std::string_view text) const {
        dbus::Writer body;
        REQUIRE(body.string(text).has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.serial;
        hdr.destination = call.sender;
        hdr.error_name = name;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_mounted(const WireMount& m) {
        mounts.push_back(m);
        dbus::Writer body;
        write_wire_mount(body, m);
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kMountTrackerPath;
        hdr.interface = kMountTrackerIface;
        hdr.member = "Mounted";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_unmounted(const WireMount& m) {
        std::erase_if(mounts, [&](const WireMount& cur) {
            return cur.dbus_id == m.dbus_id && cur.object_path == m.object_path;
        });
        dbus::Writer body;
        write_wire_mount(body, m);
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kMountTrackerPath;
        hdr.interface = kMountTrackerIface;
        hdr.member = "Unmounted";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

private:
    void handle(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if (h.path == kMountTrackerPath && h.interface == kMountTrackerIface) {
            if (h.member == "ListMounts2") {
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
            if (h.member == "MountLocation") {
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
                call.op_dbus_id = std::string{*op_id};
                call.op_path = std::string{*op_path};
                REQUIRE(r.leave().has_value());
                REQUIRE(r.finish().has_value());
                if (on_mount) {
                    on_mount(std::move(call));
                } else {
                    reply_error(call, kGioNotMounted, "Location is not mountable");
                }
                return;
            }
        }
        if (h.interface == kMountIface && h.member == "Unmount") {
            ++unmount_calls;
            if (hang_unmount) {
                return;
            }
            if (!unmount_error_name.empty()) {
                dbus::Writer body;
                REQUIRE(body.string(unmount_error_msg).has_value());
                dbus::Header hdr{};
                hdr.type = dbus::MessageType::error;
                hdr.reply_serial = h.serial;
                hdr.destination = h.sender;
                hdr.error_name = unmount_error_name;
                REQUIRE(conn->send(hdr, body).has_value());
                bus->sync();
                return;
            }
            const auto it = std::ranges::find_if(
                mounts, [&](const WireMount& m) { return m.object_path == h.path; });
            WireMount removed;
            const bool found = it != mounts.end();
            if (found) {
                removed = *it;
                mounts.erase(it);
            }
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::method_return;
            hdr.reply_serial = h.serial;
            hdr.destination = h.sender;
            REQUIRE(conn->send(hdr).has_value());
            if (found) {
                dbus::Writer body;
                write_wire_mount(body, removed);
                dbus::Header sig{};
                sig.type = dbus::MessageType::signal;
                sig.path = kMountTrackerPath;
                sig.interface = kMountTrackerIface;
                sig.member = "Unmounted";
                REQUIRE(conn->send(sig, body).has_value());
            }
            bus->sync();
            return;
        }
        dbus::Writer body;
        REQUIRE(body.string("unexpected").has_value());
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = h.serial;
        hdr.destination = h.sender;
        hdr.error_name = "org.freedesktop.DBus.Error.UnknownMethod";
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }
};

void send_uevent(int peer_fd, std::string_view payload) {
    const ssize_t sent = ::send(peer_fd, payload.data(), payload.size(), 0);
    REQUIRE(sent == static_cast<ssize_t>(payload.size()));
}

std::string make_udev_uevent(std::string_view action, std::string_view devtype) {
    std::string buf;
    // Mimics systemd-udevd packet header followed by NUL-separated properties.
    buf.append("libudev\0", 8);
    buf.append(32, '\0');
    buf.append("ACTION=");
    buf.append(action);
    buf.push_back('\0');
    buf.append("SUBSYSTEM=usb");
    buf.push_back('\0');
    buf.append("DEVTYPE=");
    buf.append(devtype);
    buf.push_back('\0');
    return buf;
}

}  // namespace

TEST_CASE(
    "phones: udev parsing covers MTP, PTP, missing rules, other USB, garbage and duplicates") {
    CHECK(escape_usb_serial("Google_Pixel_8_1234-A.B~") == "Google_Pixel_8_1234-A.B~");
    CHECK(escape_usb_serial("usb:001,004/a b") == "usb%3A001%2C004%2Fa%20b");

    // Round-trip mtp:// and gphoto2:// preserving case in host (gvfs backend compares verbatim).
    {
        const std::string uri = "mtp://" + escape_usb_serial("Google_Pixel_8:ABC 1");
        const auto parsed = parse_gvfs_uri(uri);
        REQUIRE(parsed.has_value());
        CHECK(parsed->scheme == "mtp");
        CHECK(parsed->spec.type() == "mtp");
        CHECK(parsed->spec.get("host") == "Google_Pixel_8:ABC 1");
        CHECK(parsed->spec.mount_prefix == "/");
        CHECK(parsed->path == "/");
    }
    {
        const std::string uri = "gphoto2://" + escape_usb_serial("OM_System_OM-1_0042");
        const auto parsed = parse_gvfs_uri(uri);
        REQUIRE(parsed.has_value());
        CHECK(parsed->scheme == "gphoto2");
        CHECK(parsed->spec.type() == "gphoto2");
        CHECK(parsed->spec.get("host") == "OM_System_OM-1_0042");
        CHECK(parsed->spec.mount_prefix == "/");
        CHECK(parsed->path == "/");
    }

    const TempDir dir;
    // 1. MTP phone (also carrying ID_GPHOTO2=1: MTP wins).
    write_text(dir.path / "c189:2",
               "E:ID_MTP_DEVICE=1\n"
               "E:ID_GPHOTO2=1\n"
               "E:ID_SERIAL=Google_Pixel_8_ABC123\n"
               "E:ID_VENDOR_FROM_DATABASE=Google\n"
               "E:ID_MODEL_ENC=Pixel\\x208_Pro\n");
    // 2. Duplicate ID_SERIAL for the same phone: must produce only one entry.
    write_text(dir.path / "c189:9",
               "E:ID_MTP_DEVICE=1\n"
               "E:ID_SERIAL=Google_Pixel_8_ABC123\n"
               "E:ID_MODEL=Pixel_8_Duplicate\n");
    // 3. PTP camera (ID_GPHOTO2=1 without ID_MTP_DEVICE).
    write_text(dir.path / "c189:3",
               "E:ID_GPHOTO2=1\n"
               "E:ID_SERIAL=OM_Digital_OM-1_999\n"
               "E:ID_VENDOR_FROM_DATABASE=OM Digital\n"
               "E:ID_MODEL_FROM_DATABASE=OM-1\n");
    // 4. Phone without libmtp rules (:060101: interface, no ID_MTP_DEVICE/ID_GPHOTO2).
    write_text(dir.path / "c189:4",
               "E:ID_USB_INTERFACES=:060101:ff4201:\n"
               "E:ID_SERIAL=Samsung_Galaxy_NoRules\n"
               "E:ID_MODEL_ENC=Galaxy_S24\n");
    // 5. Other USB device (mouse/keyboard): ignored.
    write_text(dir.path / "c189:5",
               "E:ID_USB_INTERFACES=:030102:\n"
               "E:ID_SERIAL=Logitech_Mouse_1\n"
               "E:ID_MODEL=USB_Mouse\n");
    // 6. Fallback names ("Phone" / "Camera") when vendor & model are missing.
    write_text(dir.path / "c189:6",
               "E:ID_MTP_DEVICE=1\n"
               "E:ID_SERIAL=Nameless_MTP\n");
    write_text(dir.path / "c189:7",
               "E:ID_GPHOTO2=1\n"
               "E:ID_SERIAL=Nameless_PTP\n");
    // 7. Untrusted control and bidi characters in name are stripped.
    write_text(dir.path / "c189:8",
               "E:ID_MTP_DEVICE=1\n"
               "E:ID_SERIAL=Bidi_Phone\n"
               "E:ID_MODEL=Evil\x07\x1b\xe2\x80\xaePhone\xe2\x80\x8f_X\n");
    // 8. Oversized file (> kMaxUdevFileBytes): ignored.
    {
        std::string huge = "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Huge_Phone\n";
        huge.append(nordend::platform::kMaxUdevFileBytes + 128, 'A');
        write_text(dir.path / "c189:10", huge);
    }
    // 9. Garbage, non-c189 files, symlink, control bytes in ID_SERIAL: all ignored.
    write_text(dir.path / "b8:0", "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Block_Not_Usb\n");
    write_text(dir.path / "c189:bad", "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Bad_Minor\n");
    write_text(dir.path / "c189:11", "not a valid udev file at all\x00\x01\x02");
    write_text(dir.path / "c189:12", "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Bad\x07Serial\n");
    write_text(dir.path / "c189:13",
               "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=" +
                   std::string(nordend::platform::kMaxUsbSerialBytes + 10, 'S') + "\n");
    fs::create_symlink(dir.path / "c189:6", dir.path / "c189:14");

    const std::vector<UsbDevice> found = scan_udev_usb_devices(dir.path);
    REQUIRE(found.size() == 6);

    const auto by_serial = [&](std::string_view serial) -> const UsbDevice* {
        const auto it = std::ranges::find(found, serial, &UsbDevice::serial);
        return it == found.end() ? nullptr : &*it;
    };

    const UsbDevice* pixel = by_serial("Google_Pixel_8_ABC123");
    REQUIRE(pixel != nullptr);
    CHECK(pixel->kind == UsbDevice::Kind::phone);
    CHECK(pixel->uri == "mtp://Google_Pixel_8_ABC123");
    CHECK(pixel->name == "Google Pixel 8 Pro");

    const UsbDevice* cam = by_serial("OM_Digital_OM-1_999");
    REQUIRE(cam != nullptr);
    CHECK(cam->kind == UsbDevice::Kind::camera);
    CHECK(cam->uri == "gphoto2://OM_Digital_OM-1_999");
    CHECK(cam->name == "OM Digital OM-1");

    const UsbDevice* no_rules = by_serial("Samsung_Galaxy_NoRules");
    REQUIRE(no_rules != nullptr);
    CHECK(no_rules->kind == UsbDevice::Kind::phone_no_rules);
    CHECK(no_rules->uri.empty());
    CHECK(no_rules->name == "Galaxy S24");

    const UsbDevice* nameless_mtp = by_serial("Nameless_MTP");
    REQUIRE(nameless_mtp != nullptr);
    CHECK(nameless_mtp->name == "Phone");
    CHECK(nameless_mtp->fallback_name);

    const UsbDevice* nameless_ptp = by_serial("Nameless_PTP");
    REQUIRE(nameless_ptp != nullptr);
    CHECK(nameless_ptp->name == "Camera");
    CHECK(nameless_ptp->fallback_name);

    const UsbDevice* bidi = by_serial("Bidi_Phone");
    REQUIRE(bidi != nullptr);
    CHECK(bidi->name == "EvilPhone X");

    // Non-existent udev directory quietly yields nothing.
    CHECK(scan_udev_usb_devices(dir.path / "missing").empty());

    // Direct parser checks for uevent payload filter.
    const std::string usb_ev = make_udev_uevent("add", "usb_device");
    const std::string iface_ev = make_udev_uevent("add", "usb_interface");
    CHECK(is_usb_device_uevent(usb_ev));
    CHECK_FALSE(is_usb_device_uevent(iface_ev));
    CHECK_FALSE(is_usb_device_uevent(std::span<const char>{}));
}

TEST_CASE("phones: UsbDevices rejects untrusted uid, ignores non-usb_device, coalesces bursts") {
    const TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 2};

    // 1. Untrusted uid: events sent by our uid are ignored when trusted_uid differs.
    {
        std::array<int, 2> pair{-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair.data()) ==
                0);
        const uid_t foreign_trusted = ::geteuid() == 0 ? 1U : 0U;
        int changes = 0;
        UsbDevices watcher{loop, pool, [&] { ++changes; }, dir.path, pair[0], foreign_trusted,
                           15ms};
        REQUIRE(run_until(loop, [&] { return watcher.scan_count() == 1; }));

        write_text(dir.path / "c189:2",
                   "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Foreign_Test\nE:ID_MODEL=Pixel\n");
        send_uevent(pair[1], make_udev_uevent("add", "usb_device"));
        run_for(loop, 60ms);
        CHECK(watcher.scan_count() == 1);
        CHECK(watcher.devices().empty());
        CHECK(changes == 0);
        ::close(pair[1]);
        fs::remove(dir.path / "c189:2");
    }

    // 2. Trusted uid: non-usb_device ignored, burst of 10 usb_device events -> 1 scan, unplug
    // removes the device.
    {
        std::array<int, 2> pair{-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair.data()) ==
                0);
        int changes = 0;
        UsbDevices watcher{loop, pool, [&] { ++changes; }, dir.path, pair[0], ::geteuid(), 25ms};
        REQUIRE(run_until(loop, [&] { return watcher.scan_count() == 1; }));
        CHECK(watcher.devices().empty());

        // Non-usb_device event must not trigger a scan.
        send_uevent(pair[1], make_udev_uevent("add", "usb_interface"));
        run_for(loop, 60ms);
        CHECK(watcher.scan_count() == 1);

        // Burst of 10 usb_device events -> coalesced into one single scan.
        write_text(dir.path / "c189:3",
                   "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Burst_Phone\nE:ID_MODEL=Pixel_9\n");
        for (int i = 0; i < 10; ++i) {
            send_uevent(pair[1], make_udev_uevent("add", "usb_device"));
        }
        REQUIRE(run_until(loop, [&] { return watcher.scan_count() == 2; }));
        run_for(loop, 60ms);
        CHECK(watcher.scan_count() == 2);
        REQUIRE(watcher.devices().size() == 1);
        CHECK(watcher.devices().front().name == "Pixel 9");
        CHECK(changes == 1);

        // Unplug removes the device.
        fs::remove(dir.path / "c189:3");
        send_uevent(pair[1], make_udev_uevent("remove", "usb_device"));
        REQUIRE(run_until(loop, [&] { return watcher.devices().empty(); }));
        CHECK(watcher.scan_count() == 3);
        CHECK(changes == 2);
        ::close(pair[1]);
    }
}

TEST_CASE("phones: LazyGvfs stays dormant without phones and with rule-less phones") {
    const TempDir dir;
    EventLoop loop;
    int changed = 0;
    LazyGvfs gvfs{loop, [&] { ++changed; },
                  dbus::Address{dbus::AddressKind::unix_path, (dir.path / "nope").string(), {}},
                  dir.path / "gvfs"};

    std::vector<Place> base{
        {.section = Place::Section::places,
         .label = "Home",
         .path = dir.path,
         .icon = "home",
         .key = "home"},
        {.section = Place::Section::drives,
         .label = "File system",
         .path = "/",
         .icon = "server",
         .key = "filesystem"},
    };
    const std::vector<Place> applied_none = gvfs.apply(base);
    CHECK_FALSE(gvfs.has_client());
    CHECK(applied_none.size() == 2);

    // Rule-less phone (:060101:) has no URI to mount -> LazyGvfs still does not start a client.
    const std::vector<UsbDevice> no_rules{
        {.kind = UsbDevice::Kind::phone_no_rules,
         .id = "usb:no-rules-1",
         .serial = "NoRules_1",
         .uri = {},
         .name = "Galaxy S24",
         .fallback_name = false},
    };
    const std::vector<Place> with_norules = with_usb_devices(base, no_rules);
    const std::vector<Place> applied_norules = gvfs.apply(with_norules);
    CHECK_FALSE(gvfs.has_client());
    REQUIRE(applied_norules.size() == 3);
    CHECK(applied_norules.back().section == Place::Section::drives);
    CHECK(applied_norules.back().icon == "usb");
    CHECK(applied_norules.back().network.needs_rules);
    CHECK_FALSE(applied_norules.back().disk.mounted);
}

TEST_CASE("phones: sidebar mount, busy errors, unplug while connecting/open, empty storage, UI") {
    const TempDir dir;
    const PrivateBus private_bus{dir.path / "bus.sock"};
    if (!private_bus.running()) {
        MESSAGE("dbus-daemon not found: skipped");
        return;
    }
    const dbus::Address bus_addr{
        dbus::AddressKind::unix_path, (dir.path / "bus.sock").string(), {}};
    const fs::path gvfs_root = dir.path / "gvfs";
    const fs::path phone_mp = gvfs_root / "mtp:host=Google_Pixel_8";
    const fs::path cam_mp = gvfs_root / "gphoto2:host=OM_1";
    const fs::path local_dir = dir.path / "local";
    const fs::path udev_dir = dir.path / "udev";
    fs::create_directories(phone_mp);
    fs::create_directories(cam_mp / "DCIM");
    fs::create_directories(local_dir);
    fs::create_directories(udev_dir);
    write_text(cam_mp / "DCIM" / "P001.JPG", "camera-photo");
    const fs::path mountinfo = write_mountinfo(dir.path, gvfs_root, "fuse.gvfsd-fuse");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    PhoneGvfsd gvfsd{loop, bus_addr};

    // Browser MUST be created after LazyGvfs so Browser is destroyed first.
    std::function<void()> refresh_places;
    LazyGvfs gvfs{loop,
                  [&] {
                      if (refresh_places) {
                          refresh_places();
                      }
                  },
                  bus_addr, gvfs_root};
    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_mountinfo(mountinfo);

    std::array<int, 2> sock_pair{-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sock_pair.data()) ==
            0);
    UsbDevices usb{loop,
                   pool,
                   [&] {
                       if (refresh_places) {
                           refresh_places();
                       }
                   },
                   udev_dir,
                   sock_pair[0],
                   ::geteuid(),
                   15ms};

    refresh_places = [&] {
        std::vector<Place> list{
            {.section = Place::Section::places,
             .label = "Home",
             .path = local_dir,
             .icon = "home",
             .key = "home"},
            {.section = Place::Section::drives,
             .label = "File system",
             .path = "/",
             .icon = "server",
             .key = "filesystem"},
        };
        list = with_usb_devices(std::move(list), usb.devices());
        list = browser.with_typed_shares(std::move(list));
        list = gvfs.apply(std::move(list));
        browser.set_places(std::move(list));
    };
    nordend::views::NetworkShares shares = make_network_shares(gvfs, &pool);
    shares.refresh = refresh_places;
    browser.set_network_shares(std::move(shares));
    browser.open(local_dir);
    REQUIRE(run_until(loop, [&] { return usb.scan_count() == 1; }));
    refresh_places();
    CHECK_FALSE(gvfs.has_client());  // No phone plugged in yet.

    // 1. Phone without libmtp rules: clicking explains missing gvfs-mtp / gvfs-backends.
    write_text(
        udev_dir / "c189:1",
        "E:ID_USB_INTERFACES=:060101:\nE:ID_SERIAL=NoRulesPhone\nE:ID_MODEL=Pixel_NoRules\n");
    send_uevent(sock_pair[1], make_udev_uevent("add", "usb_device"));
    REQUIRE(run_until(loop, [&] {
        return std::ranges::any_of(browser.sidebar().places(),
                                   [](const Place& p) { return p.label == "Pixel NoRules"; });
    }));
    CHECK_FALSE(gvfs.has_client());
    {
        const auto it =
            std::ranges::find(browser.sidebar().places(), "Pixel NoRules", &Place::label);
        REQUIRE(it != browser.sidebar().places().end());
        browser.open_place(*it);
        CHECK(browser.status_bar().message().contains("gvfs-mtp"));
        CHECK(browser.status_bar().message().contains("gvfs-backends"));
    }
    fs::remove(udev_dir / "c189:1");
    send_uevent(sock_pair[1], make_udev_uevent("remove", "usb_device"));
    REQUIRE(run_until(loop, [&] { return usb.devices().empty(); }));

    // 2. Plug in MTP phone + PTP camera: drives_order / drives_hidden work on them.
    write_text(udev_dir / "c189:2",
               "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Google_Pixel_8\nE:ID_MODEL=Pixel_8\n");
    write_text(udev_dir / "c189:3", "E:ID_GPHOTO2=1\nE:ID_SERIAL=OM_1\nE:ID_MODEL=OM-1\n");
    send_uevent(sock_pair[1], make_udev_uevent("add", "usb_device"));
    REQUIRE(run_until(loop, [&] { return usb.devices().size() == 2; }));
    REQUIRE(gvfs.has_client());
    {
        const auto find_drive = [&](std::string_view label) -> const Place* {
            const auto& ps = browser.sidebar().places();
            const auto it = std::ranges::find(ps, label, &Place::label);
            return it == ps.end() ? nullptr : &*it;
        };
        const Place* pixel = find_drive("Pixel 8");
        const Place* cam = find_drive("OM-1");
        REQUIRE(pixel != nullptr);
        REQUIRE(cam != nullptr);
        CHECK(pixel->section == Place::Section::drives);
        CHECK(pixel->icon == "usb");
        CHECK_FALSE(pixel->disk.mounted);
        CHECK(cam->section == Place::Section::drives);
        CHECK(cam->icon == "aperture");
        CHECK_FALSE(cam->disk.mounted);

        // Hide camera via drives_hidden, order phone first via drives_order.
        browser.set_sidebar_rules({.drives_order = {"mtp://Google_Pixel_8", "filesystem"},
                                   .drives_hidden = {"gphoto2://OM_1"}});
        CHECK(find_drive("OM-1") == nullptr);
        const auto& ps = browser.sidebar().places();
        const auto p_it = std::ranges::find(ps, "Pixel 8", &Place::label);
        const auto fs_it = std::ranges::find(ps, "filesystem", &Place::key);
        REQUIRE(p_it != ps.end());
        REQUIRE(fs_it != ps.end());
        CHECK(p_it < fs_it);
        browser.set_sidebar_rules({});
    }

    // 3. Busy errors for phone (MTP) and camera (gphoto2).
    {
        gvfsd.on_mount = [&](PhoneGvfsd::MountCall call) {
            if (call.spec.type() == "mtp") {
                gvfsd.reply_error(call, kGioFailed, "Unable to open MTP device “001,004”");
            } else {
                gvfsd.reply_error(call, kGioFailed,
                                  "Error initializing camera: -53: Could not claim the USB device");
            }
        };
        const auto pixel_it =
            std::ranges::find(browser.sidebar().places(), "Pixel 8", &Place::label);
        REQUIRE(pixel_it != browser.sidebar().places().end());
        browser.open_place(*pixel_it);
        REQUIRE(run_until(loop, [&] {
            return browser.status_bar().message().contains("in use by another program");
        }));
        CHECK(browser.status_bar().message().contains("phone"));

        const auto cam_it = std::ranges::find(browser.sidebar().places(), "OM-1", &Place::label);
        REQUIRE(cam_it != browser.sidebar().places().end());
        browser.open_place(*cam_it);
        REQUIRE(run_until(loop, [&] {
            return browser.status_bar().message().contains("camera") &&
                   browser.status_bar().message().contains("in use by another program");
        }));

        // Also LIBMTP_ERROR_CONNECTING (Code39) -> busy.
        gvfsd.on_mount = [&](PhoneGvfsd::MountCall call) {
            gvfsd.reply_error(call, kGioConnRefused, "Unable to connect to MTP device");
        };
        const auto again = std::ranges::find(browser.sidebar().places(), "Pixel 8", &Place::label);
        REQUIRE(again != browser.sidebar().places().end());
        browser.open_place(*again);
        REQUIRE(run_until(loop, [&] {
            return browser.status_bar().message().contains("phone") &&
                   browser.status_bar().message().contains("in use by another program");
        }));
    }

    // 4. Unplug while connecting: row disappears, connect cancelled cleanly.
    {
        std::optional<PhoneGvfsd::MountCall> held;
        gvfsd.on_mount = [&](PhoneGvfsd::MountCall call) { held = std::move(call); };
        const auto cam_it = std::ranges::find(browser.sidebar().places(), "OM-1", &Place::label);
        REQUIRE(cam_it != browser.sidebar().places().end());
        browser.open_place(*cam_it);
        REQUIRE(run_until(loop, [&] { return held.has_value(); }));
        {
            const auto it = std::ranges::find(browser.sidebar().places(), "OM-1", &Place::label);
            REQUIRE(it != browser.sidebar().places().end());
            CHECK(it->network.connecting);
        }
        // Pull the cable while MountLocation is still pending.
        fs::remove(udev_dir / "c189:3");
        send_uevent(sock_pair[1], make_udev_uevent("remove", "usb_device"));
        REQUIRE(run_until(loop, [&] {
            return std::ranges::none_of(browser.sidebar().places(),
                                        [](const Place& p) { return p.label == "OM-1"; });
        }));
        CHECK(browser.status_bar().message().contains("disconnected"));
        // Late error reply from gvfsd is harmless.
        gvfsd.reply_error(*held, kGioNotMounted, "gone");
        run_for(loop, 20ms);
    }

    // 5. Phone mounted by another program is shown as connected; empty storage root shows unlock
    // prompt; F5 refreshes once unlocked; phone UI hides forbidden items; busy unmount message.
    const WireMount pixel_mount{
        .dbus_id = gvfsd.unique_name(),
        .object_path = "/org/gtk/vfs/mount/pixel",
        .display_name = "Pixel 8",
        .stable_name = "mtp:host=Google_Pixel_8",
        .fuse_mountpoint = phone_mp.string(),
        .spec = device_spec("mtp", "Google_Pixel_8"),
    };
    gvfsd.emit_mounted(pixel_mount);
    REQUIRE(run_until(loop, [&] {
        const auto& ps = browser.sidebar().places();
        const auto it = std::ranges::find(ps, "Pixel 8", &Place::label);
        return it != ps.end() && it->network.mounted && it->disk.mounted && it->path == phone_mp;
    }));

    // Open phone root (empty -> locked / charging-only phone).
    {
        const auto it = std::ranges::find(browser.sidebar().places(), "Pixel 8", &Place::label);
        REQUIRE(it != browser.sidebar().places().end());
        browser.open_place(*it);
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == phone_mp && !f->model().loading();
        }));
        const std::shared_ptr<Folder> root = browser.columns().focused_folder();
        REQUIRE(root != nullptr);
        CHECK(root->is_phone());
        CHECK(root->is_phone_root());
        CHECK(nordend::views::empty_text(*root) ==
              "Unlock the phone and allow file transfer, then press F5");

        // Context menu on empty phone folder omits New Folder, New File and Paste.
        browser.open_menu_from_keyboard();
        REQUIRE(browser.context_menu().is_open());
        const auto menu_has = [&](std::string_view id) {
            return std::ranges::any_of(browser.context_menu().items(),
                                       [id](const auto& item) { return item.id == id; });
        };
        CHECK_FALSE(menu_has("new_folder"));
        CHECK_FALSE(menu_has("new_file"));
        CHECK_FALSE(menu_has("paste"));
        browser.context_menu().close();

        // User unlocks the phone: storage folder appears, F5 refreshes.
        fs::create_directories(phone_mp / "Internal" / "EmptySub");
        write_text(phone_mp / "Internal" / "IMG_1.JPG", "photo");
        nordend::ui::KeyEvent f5;
        f5.keysym = XKB_KEY_F5;
        browser.key(f5, Browser::Clock::now());
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && !f->model().loading() && f->entries().size() == 1;
        }));
    }

    // Subfolder on phone: empty subfolder says "Empty folder", entry menu hides delete/rename/cut.
    {
        browser.open(phone_mp / "Internal" / "EmptySub");
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == phone_mp / "Internal" / "EmptySub" && !f->model().loading();
        }));
        const std::shared_ptr<Folder> empty_sub = browser.columns().focused_folder();
        REQUIRE(empty_sub != nullptr);
        CHECK(empty_sub->is_phone());
        CHECK_FALSE(empty_sub->is_phone_root());
        CHECK(nordend::views::empty_text(*empty_sub) == "Empty folder");

        browser.open(phone_mp / "Internal");
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == phone_mp / "Internal" && !f->model().loading();
        }));
        const std::shared_ptr<Folder> internal = browser.columns().focused_folder();
        REQUIRE(internal != nullptr);
        internal->select_name("IMG_1.JPG");
        browser.open_menu_from_keyboard();
        REQUIRE(browser.context_menu().is_open());
        const auto menu_has = [&](std::string_view id) {
            return std::ranges::any_of(browser.context_menu().items(),
                                       [id](const auto& item) { return item.id == id; });
        };
        CHECK(menu_has("copy"));
        CHECK_FALSE(menu_has("cut"));
        CHECK_FALSE(menu_has("paste"));
        CHECK_FALSE(menu_has("rename"));
        CHECK_FALSE(menu_has("batch_rename"));
        CHECK_FALSE(menu_has("trash"));
        CHECK_FALSE(menu_has("erase"));
        CHECK_FALSE(menu_has("create_link"));
        CHECK_FALSE(menu_has("compress_zip"));
        CHECK_FALSE(menu_has("compress_tar"));
        browser.context_menu().close();

        // Command palette omits forbidden write/delete/rename commands on a phone too.
        const std::vector<nordend::views::PaletteItem> palette = browser.palette_items();
        const auto palette_has = [&](std::string_view id) {
            return std::ranges::any_of(palette, [id](const auto& item) { return item.id == id; });
        };
        CHECK(palette_has("command:copy"));
        CHECK_FALSE(palette_has("command:cut"));
        CHECK_FALSE(palette_has("command:paste"));
        CHECK_FALSE(palette_has("command:new_folder"));
        CHECK_FALSE(palette_has("command:new_file"));
        CHECK_FALSE(palette_has("command:rename"));
        CHECK_FALSE(palette_has("command:batch_rename"));
        CHECK_FALSE(palette_has("command:trash"));
        CHECK_FALSE(palette_has("command:erase"));
        CHECK_FALSE(palette_has("command:create_link"));
    }

    // 6. Unmounting a busy phone shows the same message as disks.
    {
        gvfsd.unmount_error_name = std::string{kGioBusy};
        gvfsd.unmount_error_msg = "Mount is busy";
        const auto it = std::ranges::find(browser.sidebar().places(), "Pixel 8", &Place::label);
        REQUIRE(it != browser.sidebar().places().end());
        browser.unmount_network_place(*it);
        REQUIRE(run_until(loop, [&] {
            return browser.status_bar().message() ==
                   "“Pixel 8” is in use: close the files open from it";
        }));
        gvfsd.unmount_error_name.clear();
        gvfsd.unmount_error_msg.clear();
    }

    // 7. Pull the cable while a phone folder is open: row disappears, sole view goes home.
    {
        browser.open(phone_mp / "Internal");
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == phone_mp / "Internal" && !f->model().loading();
        }));
        const char* const env_home = std::getenv("HOME");
        const fs::path expected_home =
            (env_home != nullptr && *env_home == '/') ? fs::path{env_home} : fs::path{"/"};
        fs::remove(udev_dir / "c189:2");
        send_uevent(sock_pair[1], make_udev_uevent("remove", "usb_device"));
        gvfsd.emit_unmounted(pixel_mount);
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == expected_home &&
                   std::ranges::none_of(browser.sidebar().places(),
                                        [](const Place& p) { return p.label == "Pixel 8"; });
        }));
        CHECK(browser.tab_count() == 1);
        CHECK(browser.closed_tab_count() == 0);
        CHECK(browser.status_bar().message() == "“Pixel 8” was disconnected");
    }

    ::close(sock_pair[1]);
}

TEST_CASE("phones: unplug closes phone views safely without reopening") {
    const TempDir dir;
    const fs::path gvfs_root = dir.path / "gvfs";
    const fs::path phone_mp = gvfs_root / "mtp:host=Samsung_S24";
    const fs::path smb_mp = gvfs_root / "smb-share:server=nas,share=photos";
    const fs::path local_dir = dir.path / "local";
    fs::create_directories(phone_mp / "DCIM");
    fs::create_directories(phone_mp / "Download");
    fs::create_directories(smb_mp / "Album");
    fs::create_directories(local_dir);
    write_text(phone_mp / "DCIM" / "IMG_1.JPG", "photo-one");
    write_text(phone_mp / "Download" / "note.txt", "hello");
    write_text(smb_mp / "Album" / "a.jpg", "nas");
    const fs::path mountinfo = write_mountinfo(dir.path, gvfs_root, "fuse.gvfsd-fuse");

    const char* const env_home = std::getenv("HOME");
    const fs::path expected_home =
        (env_home != nullptr && *env_home == '/') ? fs::path{env_home} : fs::path{"/"};

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};

    auto make_phone_place = [&](bool mounted) {
        Place p{
            .section = Place::Section::drives,
            .label = "Galaxy S24",
            .path = mounted ? phone_mp : fs::path{},
            .icon = "usb",
            .disk = {.volume = {}, .mounted = mounted, .uuid = "mtp://Samsung_S24"},
        };
        p.network = {
            .uri = "mtp://Samsung_S24",
            .scheme = "mtp",
            .host = "Samsung_S24",
            .default_label = "Galaxy S24",
            .mount_point = mounted ? phone_mp : fs::path{},
            .mounted = mounted,
            .bookmarked = false,
            .dbus_id = mounted ? ":1.99" : "",
            .object_path = mounted ? "/org/gtk/vfs/mount/1" : "",
        };
        return p;
    };

    auto make_smb_place = [&](bool mounted) {
        Place p{
            .section = Place::Section::network,
            .label = "NAS",
            .path = mounted ? smb_mp : fs::path{},
            .icon = "server",
        };
        p.network = {
            .uri = "smb://nas/photos",
            .scheme = "smb",
            .host = "nas",
            .default_label = "NAS",
            .mount_point = mounted ? smb_mp : fs::path{},
            .mounted = mounted,
            .bookmarked = true,
            .dbus_id = mounted ? ":1.98" : "",
            .object_path = mounted ? "/org/gtk/vfs/mount/2" : "",
        };
        return p;
    };

    bool phone_mounted = true;
    bool smb_mounted = true;
    int unmount_calls = 0;

    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_mountinfo(mountinfo);
    browser.set_network_shares({
        .mount = [](std::string_view, const nordend::views::NetworkShares::MountCallbacks&,
                    const nordend::views::NetworkShares::Mounted&) { return 0ULL; },
        .cancel_mount = [](nordend::views::NetworkShares::MountId) {},
        .unmount = [&](const std::string&, const std::string&,
                       const nordend::views::NetworkShares::Done&) { ++unmount_calls; },
        .mounted_shares =
            [&] {
                std::vector<nordend::views::NetworkShares::MountedShare> out;
                if (phone_mounted) {
                    out.push_back({.mount_point = phone_mp, .label = "Galaxy S24"});
                }
                if (smb_mounted) {
                    out.push_back({.mount_point = smb_mp, .label = "NAS"});
                }
                return out;
            },
    });

    auto push_places = [&] {
        std::vector<Place> list{
            {.section = Place::Section::places,
             .label = "Home",
             .path = local_dir,
             .icon = "home",
             .key = "home"},
            make_smb_place(smb_mounted),
        };
        if (phone_mounted) {
            list.push_back(make_phone_place(true));
        }
        browser.set_places(std::move(list));
    };

    auto wait_folder = [&](const fs::path& expected) {
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == expected && !f->model().loading();
        }));
    };

    // 1. Multiple tabs: phone tab closes, local tab stays, Ctrl+Shift+T cannot reopen it.
    phone_mounted = true;
    smb_mounted = true;
    push_places();
    browser.open(local_dir);
    wait_folder(local_dir);
    browser.open_tab(phone_mp / "DCIM", true);
    wait_folder(phone_mp / "DCIM");
    REQUIRE(browser.tab_count() == 2);
    REQUIRE(browser.active_tab() == 1);

    // Open Quick Look and context menu on the phone view before unplugging.
    browser.columns().focused_folder()->select_name("IMG_1.JPG");
    browser.quick_look().open(browser.columns().focused_folder(), Browser::Clock::now());
    REQUIRE(browser.quick_look().is_open());
    browser.open_menu_from_keyboard();
    REQUIRE(browser.context_menu().is_open());

    phone_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 1);
    CHECK(browser.active_tab() == 0);
    CHECK(browser.columns().focused_folder()->path() == local_dir);
    CHECK_FALSE(browser.quick_look().is_open());
    CHECK_FALSE(browser.context_menu().is_open());
    CHECK(browser.closed_tab_count() == 0);
    CHECK(browser.status_bar().message() == "“Galaxy S24” was disconnected");
    CHECK(unmount_calls == 1);
    browser.reopen_tab();
    CHECK(browser.tab_count() == 1);
    CHECK(browser.columns().focused_folder()->path() == local_dir);

    // 2. Split view: phone pane closes, local pane stays unsplit (also with F2 active on phone).
    phone_mounted = true;
    push_places();
    browser.open(local_dir);
    wait_folder(local_dir);
    browser.open_in_other_pane(phone_mp / "DCIM");
    REQUIRE(browser.is_split());
    browser.switch_pane();
    wait_folder(phone_mp / "DCIM");
    browser.columns().focused_folder()->select_name("IMG_1.JPG");
    browser.name_editor().start(browser.columns().focused_folder(), "IMG_1.JPG", false);
    REQUIRE(browser.name_editor().active());
    browser.open_palette();
    REQUIRE(browser.command_palette().is_open());

    phone_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 1);
    CHECK_FALSE(browser.is_split());
    CHECK(browser.columns().focused_folder()->path() == local_dir);
    CHECK_FALSE(browser.name_editor().active());
    CHECK_FALSE(browser.command_palette().is_open());
    CHECK(browser.closed_tab_count() == 0);

    // 3. Both split panes on phone with another tab: entire tab closes; sole tab collapses to home.
    phone_mounted = true;
    push_places();
    browser.open(local_dir);
    wait_folder(local_dir);
    browser.open_tab(phone_mp / "DCIM", true);
    wait_folder(phone_mp / "DCIM");
    browser.open_in_other_pane(phone_mp / "Download");
    REQUIRE(browser.tab_count() == 2);
    REQUIRE(browser.is_split());

    phone_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 1);
    CHECK_FALSE(browser.is_split());
    CHECK(browser.columns().focused_folder()->path() == local_dir);
    CHECK(browser.closed_tab_count() == 0);

    // 3b. Sole tab split with both panes on phone: collapses to one unsplit tab in home.
    phone_mounted = true;
    push_places();
    browser.open(phone_mp / "DCIM");
    wait_folder(phone_mp / "DCIM");
    browser.open_in_other_pane(phone_mp / "Download");
    REQUIRE(browser.tab_count() == 1);
    REQUIRE(browser.is_split());

    phone_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 1);
    CHECK_FALSE(browser.is_split());
    CHECK(browser.columns().focused_folder()->path() == expected_home);
    CHECK(browser.closed_tab_count() == 0);

    // 4. All tabs on phone (including one split with both panes on phone): one unsplit tab in home.
    phone_mounted = true;
    push_places();
    browser.open(phone_mp / "DCIM");
    wait_folder(phone_mp / "DCIM");
    browser.open_in_other_pane(phone_mp / "Download");
    browser.open_tab(phone_mp / "Download", true);
    wait_folder(phone_mp / "Download");
    browser.open_tab(phone_mp, true);
    wait_folder(phone_mp);
    REQUIRE(browser.tab_count() == 3);
    browser.ask_to_run(phone_mp / "DCIM" / "IMG_1.JPG", [] {});
    REQUIRE(browser.confirm_dialog().is_open());

    phone_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 1);
    CHECK_FALSE(browser.is_split());
    CHECK(browser.columns().focused_folder()->path() == expected_home);
    CHECK_FALSE(browser.confirm_dialog().is_open());
    CHECK(browser.closed_tab_count() == 0);

    // 5. Network shares stay unchanged: disconnecting SMB marks folder disconnected instead of
    // closing the tab.
    browser.open(local_dir);
    wait_folder(local_dir);
    browser.open_tab(smb_mp / "Album", true);
    wait_folder(smb_mp / "Album");
    REQUIRE(browser.tab_count() == 2);

    smb_mounted = false;
    push_places();
    CHECK(browser.tab_count() == 2);
    CHECK(browser.columns().focused_folder()->path() == smb_mp / "Album");
    CHECK(browser.columns().focused_folder()->model().error());
    CHECK(browser.columns().focused_folder()->model().problem().contains("disconnected"));
}

TEST_CASE("phones: USB presence errno classification, BUSNUM/DEVNUM parsing and node checks") {
    // Only transport/disconnection errors and missing nodes report absent.
    CHECK(classify_usb_probe_errno(EPROTO) == UsbPresence::absent);
    CHECK(classify_usb_probe_errno(EILSEQ) == UsbPresence::absent);
    CHECK(classify_usb_probe_errno(ENODEV) == UsbPresence::absent);
    CHECK(classify_usb_probe_errno(ESHUTDOWN) == UsbPresence::absent);
    CHECK(classify_usb_probe_errno(ENOENT) == UsbPresence::absent);

    // Timeout, permission errors, symlink loops and every other error report present.
    CHECK(classify_usb_probe_errno(ETIMEDOUT) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(EACCES) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(EPERM) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(ELOOP) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(EBUSY) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(EPIPE) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(EINVAL) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(ENOTTY) == UsbPresence::present);
    CHECK(classify_usb_probe_errno(0) == UsbPresence::present);

    // Major/minor mapping for /dev/bus/usb/<bus>/<dev>.
    CHECK(usb_device_rdev(1, 1) == makedev(189, 0));
    CHECK(usb_device_rdev(5, 7) == makedev(189, 518));
    CHECK(usb_device_rdev(0, 1) == 0);
    CHECK(usb_device_rdev(1, 0) == 0);
    CHECK(usb_device_rdev(1000, 1) == 0);
    CHECK(usb_device_rdev(1, 129) == 0);

    // BUSNUM/DEVNUM parsed from udev file; invalid or partial values leave both 0.
    {
        const auto ok = parse_udev_usb_device(
            "E:ID_MTP_DEVICE=1\n"
            "E:ID_SERIAL=Samsung_S24\n"
            "E:BUSNUM=005\n"
            "E:DEVNUM=007\n");
        REQUIRE(ok.has_value());
        CHECK(ok->has_bus_address());
        CHECK(ok->busnum == 5);
        CHECK(ok->devnum == 7);

        const auto missing_dev = parse_udev_usb_device(
            "E:ID_MTP_DEVICE=1\n"
            "E:ID_SERIAL=Samsung_S24\n"
            "E:BUSNUM=005\n");
        REQUIRE(missing_dev.has_value());
        CHECK_FALSE(missing_dev->has_bus_address());

        const auto bad_range = parse_udev_usb_device(
            "E:ID_MTP_DEVICE=1\n"
            "E:ID_SERIAL=Samsung_S24\n"
            "E:BUSNUM=005\n"
            "E:DEVNUM=200\n");
        REQUIRE(bad_range.has_value());
        CHECK_FALSE(bad_range->has_bus_address());
    }

    // Fallback to sysfs /sys/dev/char/189:<minor>/uevent when udev data lacks BUSNUM/DEVNUM.
    {
        const TempDir dir;
        const fs::path udev_dir = dir.path / "udev";
        const fs::path sysfs_dir = dir.path / "sys_dev_char";
        fs::create_directories(udev_dir);
        fs::create_directories(sysfs_dir / "189:518");
        fs::create_directories(sysfs_dir / "189:519");
        write_text(udev_dir / "c189:518", "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Sysfs_Phone\n");
        write_text(sysfs_dir / "189:518" / "uevent",
                   "MAJOR=189\nMINOR=518\nBUSNUM=005\n"
                   "DEVNUM=007\n");
        // Mismatched minor vs BUSNUM/DEVNUM is rejected.
        write_text(udev_dir / "c189:519", "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Bad_Sysfs\n");
        write_text(sysfs_dir / "189:519" / "uevent",
                   "MAJOR=189\nMINOR=519\nBUSNUM=005\n"
                   "DEVNUM=007\n");

        const std::vector<UsbDevice> found = scan_udev_usb_devices(udev_dir, sysfs_dir);
        REQUIRE(found.size() == 2);
        CHECK(found[0].serial == "Sysfs_Phone");
        CHECK(found[0].busnum == 5);
        CHECK(found[0].devnum == 7);
        CHECK(found[1].serial == "Bad_Sysfs");
        CHECK_FALSE(found[1].has_bus_address());
    }

    // Device node verification: missing node = absent; regular file or symlink = present (never
    // ioctled).
    {
        const TempDir dir;
        const fs::path dev_root = dir.path / "bus_usb";
        fs::create_directories(dev_root / "005");
        CHECK(probe_usb_device(5, 7, dev_root) == UsbPresence::absent);
        CHECK(probe_usb_device(6, 1, dev_root) == UsbPresence::absent);

        // Regular file (not a character device) is rejected as indeterminate (present).
        write_text(dev_root / "005" / "007", "not-a-usb-char-dev");
        CHECK(probe_usb_device(5, 7, dev_root) == UsbPresence::present);

        // Symlink to another path is never followed (ELOOP -> present).
        fs::create_symlink(dev_root / "005" / "007", dev_root / "005" / "008");
        CHECK(probe_usb_device(5, 8, dev_root) == UsbPresence::present);

        // Missing usb root directory reports present (safe fallback without /dev/bus/usb).
        CHECK(probe_usb_device(5, 7, dir.path / "missing_usb") == UsbPresence::present);
    }
}

TEST_CASE("phones: presence polling, transient errors, unlock gating, return and hung unmount") {
    const TempDir dir;
    const fs::path gvfs_root = dir.path / "gvfs";
    const fs::path phone_mp = gvfs_root / "mtp:host=Samsung_S24";
    const fs::path local_dir = dir.path / "local";
    const fs::path udev_dir = dir.path / "udev";
    fs::create_directories(phone_mp);
    fs::create_directories(local_dir);
    fs::create_directories(udev_dir);
    const fs::path mountinfo = write_mountinfo(dir.path, gvfs_root, "fuse.gvfsd-fuse");

    const char* const env_home = std::getenv("HOME");
    const fs::path expected_home =
        (env_home != nullptr && *env_home == '/') ? fs::path{env_home} : fs::path{"/"};

    EventLoop loop;
    WorkerPool pool{loop, 3};
    DirectoryWatcher watcher{loop};

    std::array<int, 2> sock_pair{-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sock_pair.data()) ==
            0);

    std::function<void()> refresh_places;
    UsbDevices usb{loop,
                   pool,
                   [&] {
                       if (refresh_places) {
                           refresh_places();
                       }
                   },
                   udev_dir,
                   sock_pair[0],
                   ::geteuid(),
                   15ms};

    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_mountinfo(mountinfo);

    struct ProbeGate {
        std::mutex mu;
        std::condition_variable cv;
        bool hold{false};
        UsbPresence next{UsbPresence::present};
        std::uint64_t answered{0};

        ~ProbeGate() {
            {
                const std::scoped_lock lock{mu};
                hold = false;
            }
            cv.notify_all();
        }
    } gate;

    auto fake_now = UsbDevices::Clock::time_point{} + 100s;
    usb.set_presence_probe(
        [&](std::uint32_t /*bus*/, std::uint32_t /*dev*/) {
            std::unique_lock lock{gate.mu};
            gate.cv.wait(lock, [&] { return !gate.hold; });
            ++gate.answered;
            return gate.next;
        },
        [&] { return fake_now; }, 30ms, 15ms);

    // Switches the probe result and drains any in-flight probe that already read the old value.
    const auto set_probe = [&](UsbPresence next) {
        std::uint64_t pending = 0;
        {
            const std::scoped_lock lock{gate.mu};
            gate.next = next;
            pending = gate.answered;
        }
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= pending; }));
    };

    bool gvfs_mounted = false;
    bool hang_unmount = false;
    int unmount_calls = 0;

    refresh_places = [&] {
        std::vector<Place> list{
            {.section = Place::Section::places,
             .label = "Home",
             .path = local_dir,
             .icon = "home",
             .key = "home"},
        };
        list = with_usb_devices(std::move(list), usb.devices());
        for (Place& p : list) {
            if (p.is_gvfs_device() && p.network.uri == "mtp://Samsung_S24" && gvfs_mounted) {
                p.path = phone_mp;
                p.disk.mounted = true;
                p.network.mounted = true;
                p.network.mount_point = phone_mp;
                p.network.dbus_id = ":1.99";
                p.network.object_path = "/org/gtk/vfs/mount/1";
            }
        }
        usb.set_mounted_devices(mounted_usb_devices(list));
        browser.set_places(std::move(list));
    };

    browser.set_network_shares({
        .mount = [](std::string_view, const nordend::views::NetworkShares::MountCallbacks&,
                    const nordend::views::NetworkShares::Mounted&) { return 0ULL; },
        .cancel_mount = [](nordend::views::NetworkShares::MountId) {},
        .unmount =
            [&](const std::string&, const std::string&,
                const nordend::views::NetworkShares::Done& done) {
                ++unmount_calls;
                if (hang_unmount) {
                    return;  // Simulate a hung gvfsd-mtp that never replies.
                }
                gvfs_mounted = false;
                if (done) {
                    done({});
                }
                refresh_places();
            },
        .mounted_shares =
            [&] {
                std::vector<nordend::views::NetworkShares::MountedShare> out;
                if (gvfs_mounted) {
                    out.push_back(
                        {.mount_point = phone_mp, .label = "Galaxy S24", .is_device = true});
                }
                return out;
            },
        .probe_phone =
            [&](const fs::path& path, std::function<void(bool)> done) {
                return usb.probe_path(path, std::move(done));
            },
    });

    browser.open(local_dir);
    REQUIRE(run_until(loop, [&] { return usb.scan_count() == 1; }));
    refresh_places();

    // 1. No phone mounted -> zero presence timers.
    CHECK_FALSE(usb.has_presence_timer());

    // Plugged in udev, not yet mounted in gvfs -> still zero presence timers.
    write_text(udev_dir / "c189:518",
               "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Samsung_S24\nE:ID_MODEL=Galaxy_S24\n"
               "E:BUSNUM=005\nE:DEVNUM=007\n");
    send_uevent(sock_pair[1], make_udev_uevent("add", "usb_device"));
    REQUIRE(run_until(loop, [&] { return usb.devices().size() == 1; }));
    CHECK_FALSE(usb.has_presence_timer());

    // 2. Mount phone in gvfs -> presence timer arms; locked empty phone root waits for probe
    // before showing "Unlock the phone…" (no flicker).
    {
        const std::scoped_lock lock{gate.mu};
        gate.hold = true;
        gate.next = UsbPresence::present;
    }
    gvfs_mounted = true;
    refresh_places();
    CHECK(usb.has_presence_timer());

    browser.open(phone_mp);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> f = browser.columns().focused_folder();
        return f && f->path() == phone_mp && !f->model().loading();
    }));
    const std::shared_ptr<Folder> root = browser.columns().focused_folder();
    REQUIRE(root != nullptr);
    CHECK(root->is_phone_root());
    // While probe is still in flight, empty_text must be empty (no premature unlock flash).
    CHECK(nordend::views::empty_text(*root).empty());

    // Release probe returning present -> "Unlock the phone…" now appears.
    {
        const std::scoped_lock lock{gate.mu};
        gate.hold = false;
    }
    gate.cv.notify_all();
    REQUIRE(run_until(loop, [&] {
        return nordend::views::empty_text(*root) ==
               "Unlock the phone and allow file transfer, then press F5";
    }));

    // 3. Timeout and permission errors count as present (device stays).
    {
        set_probe(classify_usb_probe_errno(ETIMEDOUT));
        const std::uint64_t before = usb.probe_count();
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= before + 2; }));
        set_probe(classify_usb_probe_errno(EACCES));
        const std::uint64_t mid = usb.probe_count();
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= mid + 2; }));
        CHECK(usb.devices().size() == 1);
        CHECK(browser.columns().focused_folder()->path() == phone_mp);
    }

    // 4. Single transient absent error (and an early second absent before confirm_interval)
    // changes nothing; recovering to present clears the pending confirmation.
    {
        set_probe(UsbPresence::absent);
        const std::uint64_t before = usb.probe_count();
        // Press F5 to trigger immediate probe (1st absent at fake_now).
        nordend::ui::KeyEvent f5;
        f5.keysym = XKB_KEY_F5;
        browser.key(f5, Browser::Clock::now());
        REQUIRE(run_until(loop, [&] {
            return usb.probe_count() >= before + 1 &&
                   !browser.columns().focused_folder()->model().loading();
        }));
        CHECK(usb.devices().size() == 1);
        CHECK(browser.columns().focused_folder()->path() == phone_mp);
        // Empty phone root must NOT flash "Unlock the phone…" when absent.
        CHECK(nordend::views::empty_text(*browser.columns().focused_folder()).empty());

        // Trigger another probe immediately with fake_now unchanged (< confirm_interval): still not
        // disconnected.
        const std::uint64_t mid = usb.probe_count();
        CHECK(usb.probe_path(phone_mp));
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= mid + 1; }));
        CHECK(usb.devices().size() == 1);

        // Device recovers on the confirming probe after confirm_interval.
        set_probe(UsbPresence::present);
        const std::uint64_t recover_before = usb.probe_count();
        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= recover_before + 1; }));
        CHECK(usb.devices().size() == 1);
        CHECK(browser.columns().focused_folder()->path() == phone_mp);
    }

    // 5. Read error on a mounted phone folder triggers an immediate probe.
    {
        const std::uint64_t before = usb.probe_count();
        browser.open(phone_mp / "DoesNotExist");
        REQUIRE(run_until(loop, [&] { return usb.probe_count() > before; }));
        browser.open(phone_mp);
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == phone_mp && !f->model().loading();
        }));
    }

    // 6. Silent unplug (no udev event) + hung gvfs unmount: 2 consecutive absents after
    // confirm_interval remove row, close/leave view to home, show one message, stop timers, and
    // never block even when gvfs Unmount never replies.
    hang_unmount = true;
    {
        set_probe(UsbPresence::absent);
        const std::uint64_t before = usb.probe_count();
        CHECK(usb.probe_path(phone_mp));
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= before + 1; }));
        CHECK(usb.devices().size() == 1);

        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return usb.devices().empty(); }));
        CHECK(unmount_calls == 1);
        CHECK(browser.status_bar().message() == "“Galaxy S24” was disconnected");
        CHECK(browser.columns().focused_folder()->path() == expected_home);
        CHECK_FALSE(usb.has_presence_timer());
        CHECK(std::ranges::none_of(browser.sidebar().places(),
                                   [](const Place& p) { return p.label == "Galaxy S24"; }));
    }

    // 7. Return with the SAME busnum/devnum: rechecked on udev event and on window focus.
    // Still absent on focus -> stays hidden.
    {
        const std::uint64_t before = usb.probe_count();
        usb.recheck_gone();
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= before + 1; }));
        CHECK(usb.devices().empty());
    }
    // Answers again -> udev event restores the row.
    set_probe(UsbPresence::present);
    send_uevent(sock_pair[1], make_udev_uevent("change", "usb_device"));
    REQUIRE(run_until(loop, [&] { return usb.devices().size() == 1; }));
    CHECK(std::ranges::any_of(browser.sidebar().places(),
                              [](const Place& p) { return p.label == "Galaxy S24"; }));

    // Hide it again silently, then restore via window focus (recheck_gone).
    gvfs_mounted = true;
    hang_unmount = false;
    refresh_places();
    {
        set_probe(UsbPresence::absent);
        const std::uint64_t before = usb.probe_count();
        CHECK(usb.probe_path(phone_mp));
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= before + 1; }));
        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return usb.devices().empty(); }));
    }
    set_probe(UsbPresence::present);
    usb.recheck_gone();
    REQUIRE(run_until(loop, [&] { return usb.devices().size() == 1; }));

    // 8. Return with a NEW device number (005/008) restores the row immediately even if the old
    // stuck udev file (005/007) still exists with the same ID_SERIAL.
    gvfs_mounted = true;
    refresh_places();
    {
        set_probe(UsbPresence::absent);
        const std::uint64_t before = usb.probe_count();
        CHECK(usb.probe_path(phone_mp));
        REQUIRE(run_until(loop, [&] { return usb.probe_count() >= before + 1; }));
        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return usb.devices().empty(); }));
    }
    write_text(udev_dir / "c189:519",
               "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Samsung_S24\nE:ID_MODEL=Galaxy_S24\n"
               "E:BUSNUM=005\nE:DEVNUM=008\n");
    send_uevent(sock_pair[1], make_udev_uevent("add", "usb_device"));
    REQUIRE(run_until(
        loop, [&] { return usb.devices().size() == 1 && usb.devices().front().devnum == 8; }));
    CHECK(std::ranges::any_of(browser.sidebar().places(),
                              [](const Place& p) { return p.label == "Galaxy S24"; }));

    ::close(sock_pair[1]);
}

TEST_CASE("phones: silent unplug over gvfsd with hung unmount does not block") {
    const TempDir dir;
    const PrivateBus private_bus{dir.path / "bus.sock"};
    if (!private_bus.running()) {
        MESSAGE("dbus-daemon not found: skipped");
        return;
    }
    const dbus::Address bus_addr{
        dbus::AddressKind::unix_path, (dir.path / "bus.sock").string(), {}};
    const fs::path gvfs_root = dir.path / "gvfs";
    const fs::path phone_mp = gvfs_root / "mtp:host=Samsung_Hung";
    const fs::path local_dir = dir.path / "local";
    const fs::path udev_dir = dir.path / "udev";
    fs::create_directories(phone_mp / "DCIM");
    fs::create_directories(local_dir);
    fs::create_directories(udev_dir);
    write_text(phone_mp / "DCIM" / "P1.JPG", "photo");
    write_text(udev_dir / "c189:518",
               "E:ID_MTP_DEVICE=1\nE:ID_SERIAL=Samsung_Hung\nE:ID_MODEL=Galaxy_Hung\n"
               "E:BUSNUM=005\nE:DEVNUM=007\n");
    const fs::path mountinfo = write_mountinfo(dir.path, gvfs_root, "fuse.gvfsd-fuse");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    PhoneGvfsd gvfsd{loop, bus_addr};
    gvfsd.hang_unmount = true;

    std::function<void()> refresh_places;
    LazyGvfs gvfs{loop,
                  [&] {
                      if (refresh_places) {
                          refresh_places();
                      }
                  },
                  bus_addr, gvfs_root};
    std::array<int, 2> sock_pair{-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sock_pair.data()) ==
            0);
    UsbDevices usb{loop,
                   pool,
                   [&] {
                       if (refresh_places) {
                           refresh_places();
                       }
                   },
                   udev_dir,
                   sock_pair[0],
                   ::geteuid(),
                   15ms};
    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_mountinfo(mountinfo);

    std::atomic<bool> present{true};
    auto fake_now = UsbDevices::Clock::time_point{} + 50s;
    usb.set_presence_probe(
        [&](std::uint32_t, std::uint32_t) {
            return present.load() ? UsbPresence::present : UsbPresence::absent;
        },
        [&] { return fake_now; }, 25ms, 15ms);

    refresh_places = [&] {
        std::vector<Place> list{
            {.section = Place::Section::places,
             .label = "Home",
             .path = local_dir,
             .icon = "home",
             .key = "home"},
        };
        list = with_usb_devices(std::move(list), usb.devices());
        list = gvfs.apply(std::move(list));
        usb.set_mounted_devices(mounted_usb_devices(list));
        browser.set_places(std::move(list));
    };
    nordend::views::NetworkShares shares = make_network_shares(gvfs, &pool);
    shares.refresh = refresh_places;
    shares.probe_phone = [&](const fs::path& path, std::function<void(bool)> done) {
        return usb.probe_path(path, std::move(done));
    };
    browser.set_network_shares(std::move(shares));

    REQUIRE(run_until(loop, [&] { return usb.devices().size() == 1; }));
    refresh_places();
    gvfsd.emit_mounted({
        .dbus_id = gvfsd.unique_name(),
        .object_path = "/org/gtk/vfs/mount/hung",
        .display_name = "Galaxy Hung",
        .stable_name = "mtp:host=Samsung_Hung",
        .fuse_mountpoint = phone_mp.string(),
        .spec = device_spec("mtp", "Samsung_Hung"),
    });
    REQUIRE(run_until(loop, [&] { return usb.has_presence_timer(); }));

    browser.open(local_dir);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> f = browser.columns().focused_folder();
        return f && f->path() == local_dir && !f->model().loading();
    }));
    browser.open_tab(phone_mp / "DCIM", true);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> f = browser.columns().focused_folder();
        return f && f->path() == phone_mp / "DCIM" && !f->model().loading();
    }));

    // Cable pulled silently; gvfsd never answers Unmount.
    const std::uint64_t before = usb.probe_count();
    present.store(false);
    REQUIRE(run_until(loop, [&] { return usb.probe_count() > before; }));
    fake_now += 20ms;
    REQUIRE(run_until(loop, [&] { return usb.devices().empty(); }));
    REQUIRE(run_until(loop, [&] { return gvfsd.unmount_calls == 1; }));
    CHECK(browser.tab_count() == 1);
    CHECK(browser.columns().focused_folder()->path() == local_dir);
    CHECK(browser.status_bar().message() == "“Galaxy Hung” was disconnected");
    CHECK_FALSE(usb.has_presence_timer());
    CHECK_FALSE(browser.loading());

    ::close(sock_pair[1]);
}

TEST_CASE("phones: copy engine uses one thread, warns on 0 / 0xFFFFFFFF size, handles unplug") {
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    const fs::path phone = gvfs / "mtp:host=Pixel";
    const fs::path dcim = phone / "DCIM";
    const fs::path local = dir.path / "local";
    fs::create_directories(dcim);
    fs::create_directories(local);
    const fs::path table = write_mountinfo(dir.path, gvfs, "fuse.gvfsd-fuse");

    // 1. Single thread when copying from a phone (even with threads = 0 or threads = 4).
    {
        std::vector<std::string> names;
        const std::string payload(128U * 1024U, 'P');
        for (int i = 0; i < 6; ++i) {
            std::string name = std::format("IMG_{:02d}.JPG", i);
            write_text(dcim / name, payload);
            names.push_back(std::move(name));
        }

        std::mutex mu;
        std::set<std::thread::id> copy_threads;
        const std::thread::id caller = std::this_thread::get_id();
        const TransferResult res = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = dcim,
             .names = names,
             .destination = local,
             .mount_table = table,
             .threads = 0},
            {},
            TransferCallbacks{.progress =
                                  [&](const TransferProgress& p) {
                                      if (p.preparing || p.bytes_done == 0 ||
                                          std::this_thread::get_id() == caller) {
                                          return;
                                      }
                                      {
                                          const std::scoped_lock lock{mu};
                                          copy_threads.insert(std::this_thread::get_id());
                                      }
                                      std::this_thread::sleep_for(3ms);
                                  },
                              .resolve = {}});
        CHECK(res.refused.empty());
        CHECK(res.errors.empty());
        CHECK(res.warnings.empty());
        CHECK(res.placed.size() == names.size());
        CHECK(copy_threads.size() == 1);
    }

    // 2. Zero-size file on a phone: copy is created, original stays, warning includes filename.
    {
        write_text(dcim / "zero.jpg", "");
        const TransferResult res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                              .source = dcim,
                                                              .names = {"zero.jpg"},
                                                              .destination = local,
                                                              .mount_table = table},
                                                             {}, {});
        CHECK(res.refused.empty());
        CHECK(res.errors.empty());
        CHECK(fs::exists(local / "zero.jpg"));
        CHECK(fs::exists(dcim / "zero.jpg"));
        REQUIRE(res.warnings.size() == 1);
        CHECK(res.warnings.front().contains("zero.jpg"));
    }

    // 3. Suspicious size helper covers 0 and 4 294 967 295 B only.
    CHECK(nordend::fs::is_suspicious_phone_size(0));
    CHECK(nordend::fs::is_suspicious_phone_size(4'294'967'295ULL));
    CHECK_FALSE(nordend::fs::is_suspicious_phone_size(1));
    CHECK_FALSE(nordend::fs::is_suspicious_phone_size(4'294'967'294ULL));
    CHECK_FALSE(nordend::fs::is_suspicious_phone_size(4'294'967'296ULL));

    // 4. File reported as 0 B on a phone that actually yields bytes (/proc/version): bytes are
    // copied in full and a warning with the filename is emitted.
    if (struct stat st{}; ::stat("/proc/version", &st) == 0 && st.st_size == 0) {
        const fs::path dest = dir.path / "proc_out";
        fs::create_directories(dest);
        const fs::path proc_table = write_mountinfo(dest, "/proc", "fuse.jmtpfs");
        const TransferResult res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                              .source = "/proc",
                                                              .names = {"version"},
                                                              .destination = dest,
                                                              .mount_table = proc_table},
                                                             {}, {});
        CHECK(res.refused.empty());
        CHECK(res.errors.empty());
        CHECK_FALSE(read_text(dest / "version").empty());
        REQUIRE(res.warnings.size() == 1);
        CHECK(res.warnings.front().contains("version"));
    }

    // 5. Copy longer than the device reported (file grows past fstat size during read): reported as
    // an error with the filename, and refused before replacing an existing target.
    {
        const fs::path grow_src = phone / "Grow";
        const fs::path grow_dst = dir.path / "grow_dst";
        fs::create_directories(grow_src);
        fs::create_directories(grow_dst);
        // The phone on a device of its own: files on the destination's disk can be replaced.
        const fs::path own_table = dir.path / "own_mountinfo";
        write_text(own_table, std::format("1 0 0:4095 / {} rw - fuse.gvfsd-fuse source rw\n",
                                          fs::canonical(gvfs).string()));
        const std::string initial(130U * 1024U, 'G');
        write_text(grow_src / "grow.jpg", initial);
        bool grew = false;
        const TransferResult res = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = grow_src,
             .names = {"grow.jpg"},
             .destination = grow_dst,
             .mount_table = own_table},
            {},
            TransferCallbacks{.progress =
                                  [&](const TransferProgress& p) {
                                      if (!grew && !p.preparing && p.bytes_done > 0) {
                                          grew = true;
                                          std::ofstream out{grow_src / "grow.jpg",
                                                            std::ios::binary | std::ios::app};
                                          out << std::string(1024U, 'X');
                                      }
                                  },
                              .resolve = {}});
        REQUIRE(grew);
        CHECK(fs::exists(grow_dst / "grow.jpg"));
        REQUIRE(res.errors.size() == 1);
        CHECK(res.errors.front() ==
              "grow.jpg: longer than the device said: check the copy before deleting the original");

        // Replacing an existing file refuses a copy longer than reported and keeps the old file.
        write_text(grow_src / "grow.jpg", initial);
        write_text(grow_dst / "grow.jpg", "keep-me");
        grew = false;
        const TransferResult rep = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = grow_src,
             .names = {"grow.jpg"},
             .destination = grow_dst,
             .mount_table = own_table},
            {},
            TransferCallbacks{
                .progress =
                    [&](const TransferProgress& p) {
                        if (!grew && !p.preparing && p.bytes_done > 0) {
                            grew = true;
                            std::ofstream out{grow_src / "grow.jpg",
                                              std::ios::binary | std::ios::app};
                            out << std::string(1024U, 'X');
                        }
                    },
                .resolve = [](const auto&) { return nordend::fs::Resolution::replace; }});
        REQUIRE(grew);
        CHECK(read_text(grow_dst / "grow.jpg") == "keep-me");
        REQUIRE(rep.errors.size() == 1);
        CHECK(rep.errors.front() == "grow.jpg: longer than the device said: not replaced");
    }

    // 6. Unplug during copy (next file vanishes): error includes filename, original files
    // untouched, no incomplete copy or temporary file left behind.
    {
        const fs::path unplug_src = phone / "Unplug";
        const fs::path unplug_dst = dir.path / "unplug_dst";
        fs::create_directories(unplug_src);
        fs::create_directories(unplug_dst);
        write_text(unplug_src / "a.jpg", std::string(64U * 1024U, 'A'));
        write_text(unplug_src / "b.jpg", std::string(64U * 1024U, 'B'));
        bool removed = false;
        const TransferResult res = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = unplug_src,
             .names = {"a.jpg", "b.jpg"},
             .destination = unplug_dst,
             .mount_table = table},
            {},
            TransferCallbacks{.progress =
                                  [&](const TransferProgress& p) {
                                      if (!removed && p.files_done == 1) {
                                          removed = true;
                                          std::error_code ignored;
                                          fs::remove(unplug_src / "b.jpg", ignored);
                                      }
                                  },
                              .resolve = {}});
        CHECK(fs::exists(unplug_src / "a.jpg"));
        CHECK(fs::exists(unplug_dst / "a.jpg"));
        CHECK_FALSE(fs::exists(unplug_dst / "b.jpg"));
        for (const auto& entry : fs::directory_iterator(unplug_dst)) {
            CHECK_FALSE(entry.path().filename().string().starts_with(".nordend-part-"));
        }
        REQUIRE_FALSE(res.errors.empty());
        CHECK(res.errors.front().contains("b.jpg"));
    }

    // 7. Browser copy during phone unplug: tab leaves cleanly, error names the failed file,
    // remaining originals stay untouched, and no partial copy is left behind.
    {
        const fs::path copy_src = phone / "CopyUnplug";
        const fs::path copy_dst = dir.path / "browser_copy_dst";
        fs::create_directories(copy_src);
        fs::create_directories(copy_dst);
        write_text(copy_src / "good.jpg", std::string(64U * 1024U, 'G'));
        write_text(copy_src / "gone.jpg", std::string(64U * 1024U, 'X'));

        EventLoop loop;
        WorkerPool pool{loop, 2};
        DirectoryWatcher watcher{loop};
        Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
        browser.set_mountinfo(table);

        Place phone_place{
            .section = Place::Section::drives,
            .label = "Pixel",
            .path = phone,
            .icon = "usb",
            .disk = {.volume = {}, .mounted = true, .uuid = "mtp://Pixel"},
        };
        phone_place.network = {
            .uri = "mtp://Pixel",
            .scheme = "mtp",
            .host = "Pixel",
            .default_label = "Pixel",
            .mount_point = phone,
            .mounted = true,
            .bookmarked = false,
            .dbus_id = ":1.99",
            .object_path = "/org/gtk/vfs/mount/1",
        };
        bool mounted = true;
        browser.set_network_shares({
            .mount = [](std::string_view, const nordend::views::NetworkShares::MountCallbacks&,
                        const nordend::views::NetworkShares::Mounted&) { return 0ULL; },
            .cancel_mount = [](nordend::views::NetworkShares::MountId) {},
            .unmount = [](const std::string&, const std::string&,
                          const nordend::views::NetworkShares::Done&) {},
            .mounted_shares =
                [&] {
                    std::vector<nordend::views::NetworkShares::MountedShare> out;
                    if (mounted) {
                        out.push_back({.mount_point = phone, .label = "Pixel", .is_device = true});
                    }
                    return out;
                },
        });
        browser.set_places({phone_place});

        browser.open(copy_dst);
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == copy_dst && !f->model().loading();
        }));
        browser.open_tab(copy_src, true);
        REQUIRE(run_until(loop, [&] {
            const std::shared_ptr<Folder> f = browser.columns().focused_folder();
            return f && f->path() == copy_src && !f->model().loading();
        }));
        browser.columns().focused_folder()->select_all();
        browser.take_selection(false);
        browser.select_tab(0);
        // Remove one file and disconnect the phone right as the paste starts.
        fs::remove(copy_src / "gone.jpg");
        browser.paste();
        mounted = false;
        browser.set_places({});
        REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
        CHECK(browser.tab_count() == 1);
        CHECK(browser.columns().focused_folder()->path() == copy_dst);
        CHECK(fs::exists(copy_src / "good.jpg"));
        CHECK(fs::exists(copy_dst / "good.jpg"));
        CHECK_FALSE(fs::exists(copy_dst / "gone.jpg"));
        for (const auto& entry : fs::directory_iterator(copy_dst)) {
            CHECK_FALSE(entry.path().filename().string().starts_with(".nordend-part-"));
        }
        CHECK(browser.status_bar().message().contains("gone.jpg"));
    }
}

TEST_CASE("phones: thumbnails and folder measurement are disabled on phone mounts") {
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    const fs::path phone = gvfs / "mtp:host=Pixel";
    const fs::path dcim = phone / "DCIM";
    const fs::path standalone = dir.path / "jmtpfs";
    fs::create_directories(dcim);
    fs::create_directories(standalone);
    const fs::path sample = fs::path{NORDEND_TEST_DATA} / "image" / "blocks.png";
    fs::copy_file(sample, dcim / "photo.png");
    fs::copy_file(sample, standalone / "photo.png");

    struct stat gvfs_st{};
    struct stat solo_st{};
    REQUIRE(::stat(gvfs.c_str(), &gvfs_st) == 0);
    REQUIRE(::stat(standalone.c_str(), &solo_st) == 0);
    const fs::path table = dir.path / "mountinfo";
    std::ofstream{table} << std::format(
        "1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "2 0 {}:{} / {} rw - fuse.jmtpfs jmtpfs rw\n",
        major(gvfs_st.st_dev), minor(gvfs_st.st_dev), fs::canonical(gvfs).string(),
        major(solo_st.st_dev), minor(solo_st.st_dev), fs::canonical(standalone).string());

    // 1. Folder size measurement skips phones completely without walking files.
    {
        nordend::fs::MeasureOptions opts;
        opts.mount_table = table;
        const nordend::fs::Tally gvfs_tally = nordend::fs::measure(dcim, opts, CancelToken{});
        CHECK(gvfs_tally.remote);
        CHECK(gvfs_tally.files == 0);
        CHECK(gvfs_tally.bytes == 0);

        const nordend::fs::Tally solo_tally = nordend::fs::measure(standalone, opts, CancelToken{});
        CHECK(solo_tally.remote);
        CHECK(solo_tally.files == 0);
        CHECK(solo_tally.bytes == 0);
    }

    // 2. Thumbnails are disabled on both gvfs MTP and standalone phone mounts (never generated).
    {
        EventLoop loop;
        WorkerPool pool{loop, 2};
        const fs::path cache_dir = dir.path / "cache";
        const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_dir, "nordend-test");
        int arrived = 0;
        nordend::views::Thumbnails thumbs{pool, cache, [&] { ++arrived; }};
        thumbs.set_mountinfo(table);

        CHECK(thumbs.get(dcim / "photo.png", 1'700'000'000'000'000'000LL,
                         nordend::thumbs::Size::normal) == nullptr);
        CHECK(thumbs.get(standalone / "photo.png", 1'700'000'000'000'000'000LL,
                         nordend::thumbs::Size::normal) == nullptr);
        thumbs.end_frame();
        REQUIRE(run_until(loop, [&] { return arrived == 2; }));
        CHECK(thumbs.usage().pixel_bytes == 0);
        CHECK_FALSE(fs::exists(cache_dir / "normal"));
    }
}
