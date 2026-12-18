#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/platform/file_manager_config.hpp"
#include "nordend/platform/portal.hpp"
#include "nordend/platform/systemd_mounts.hpp"
#include "nordend/platform/udisks.hpp"
#include "private_bus.hpp"
#include "reconnect_backoff.hpp"
#include "temp_dir.hpp"

using namespace std::chrono_literals;
namespace dbus = nordend::platform::dbus;
using nordend::core::EventLoop;
using nordend::platform::Appearance;
using nordend::platform::DbusLoop;
using nordend::platform::DesktopPortal;
using nordend::platform::PortalSettingKind;
using nordend::platform::SystemdMounts;
using nordend::platform::SystemdUnitEntry;
using nordend::platform::Udisks;
using nordend::platform::UdisksObject;
using nordend::test::PrivateBus;
using nordend::test::TempDir;

namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr std::string_view kUdisksService = "org.freedesktop.UDisks2";
constexpr std::string_view kUdisksRoot = "/org/freedesktop/UDisks2";
constexpr std::string_view kUdisksManagerPath = "/org/freedesktop/UDisks2/Manager";
constexpr std::string_view kObjectManagerIface = "org.freedesktop.DBus.ObjectManager";
constexpr std::string_view kBlockIface = "org.freedesktop.UDisks2.Block";
constexpr std::string_view kFsIface = "org.freedesktop.UDisks2.Filesystem";
constexpr std::string_view kDriveIface = "org.freedesktop.UDisks2.Drive";
constexpr std::string_view kLoopIface = "org.freedesktop.UDisks2.Loop";
constexpr std::string_view kManagerIface = "org.freedesktop.UDisks2.Manager";

constexpr std::string_view kPortalService = "org.freedesktop.portal.Desktop";
constexpr std::string_view kPortalPath = "/org/freedesktop/portal/desktop";
constexpr std::string_view kSettingsIface = "org.freedesktop.portal.Settings";
constexpr std::string_view kAppearanceNs = "org.freedesktop.appearance";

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

std::string read_self_comm() {
    std::ifstream in{"/proc/self/comm"};
    std::string line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }
    return line;
}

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

std::vector<std::byte> nul_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size() + 1);
    for (const char ch : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    out.push_back(std::byte{0});
    return out;
}

void write_prop_bool(dbus::Writer& w, std::string_view key, bool val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("b").has_value());
    REQUIRE(w.boolean(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_u32(dbus::Writer& w, std::string_view key, std::uint32_t val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("u").has_value());
    REQUIRE(w.uint32(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_u64(dbus::Writer& w, std::string_view key, std::uint64_t val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("t").has_value());
    REQUIRE(w.uint64(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_string(dbus::Writer& w, std::string_view key, std::string_view val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("s").has_value());
    REQUIRE(w.string(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_path(dbus::Writer& w, std::string_view key, std::string_view val) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("o").has_value());
    REQUIRE(w.object_path(val).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_ay(dbus::Writer& w, std::string_view key, std::string_view text) {
    const std::vector<std::byte> raw = nul_bytes(text);
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("ay").has_value());
    REQUIRE(w.bytes(raw).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_aay(dbus::Writer& w, std::string_view key,
                    const std::vector<std::string>& strings) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("aay").has_value());
    REQUIRE(w.open_array("ay").has_value());
    for (const std::string& item : strings) {
        const std::vector<std::byte> raw = nul_bytes(item);
        REQUIRE(w.bytes(raw).has_value());
    }
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

void write_prop_rgb(dbus::Writer& w, std::string_view key, std::array<double, 3> rgb) {
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(key).has_value());
    REQUIRE(w.open_variant("(ddd)").has_value());
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.float64(rgb[0]).has_value());
    REQUIRE(w.float64(rgb[1]).has_value());
    REQUIRE(w.float64(rgb[2]).has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
}

dbus::Message build_reply_message(const dbus::Writer& body, std::uint32_t reply_serial = 1) {
    dbus::Header header{};
    header.type = dbus::MessageType::method_return;
    header.serial = 10;
    header.reply_serial = reply_serial;
    auto msg = dbus::build_message(header, body);
    REQUIRE(msg.has_value());
    return std::move(*msg);
}

dbus::Message build_signal_message(std::string_view path, std::string_view iface,
                                   std::string_view member, const dbus::Writer& body) {
    dbus::Header header{};
    header.type = dbus::MessageType::signal;
    header.serial = 11;
    header.path = path;
    header.interface = iface;
    header.member = member;
    auto msg = dbus::build_message(header, body);
    REQUIRE(msg.has_value());
    return std::move(*msg);
}

void write_managed_objects_body(dbus::Writer& w, bool include_usb, bool include_second_usb,
                                std::string_view usb_mount) {
    REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());

    // Drive object
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.object_path("/org/freedesktop/UDisks2/drives/usb0").has_value());
    REQUIRE(w.open_array("{sa{sv}}").has_value());
    REQUIRE(w.open_dict_entry().has_value());
    REQUIRE(w.string(kDriveIface).has_value());
    REQUIRE(w.open_array("{sv}").has_value());
    write_prop_bool(w, "Removable", true);
    write_prop_bool(w, "Ejectable", true);
    write_prop_bool(w, "CanPowerOff", true);
    write_prop_string(w, "ConnectionBus", "usb");
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());
    REQUIRE(w.close().has_value());

    if (include_usb) {
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/sdb1").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kBlockIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_ay(w, "Device", "/dev/sdb1");
        write_prop_u64(w, "Size", 16000000000ULL);
        write_prop_string(w, "IdUsage", "filesystem");
        write_prop_string(w, "IdLabel", "USBSTICK");
        write_prop_string(w, "IdUUID", "1234-ABCD");
        write_prop_bool(w, "HintIgnore", false);
        write_prop_bool(w, "HintSystem", false);
        write_prop_path(w, "Drive", "/org/freedesktop/UDisks2/drives/usb0");
        write_prop_bool(w, "ReadOnly", false);
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kFsIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        std::vector<std::string> mounts;
        if (!usb_mount.empty()) {
            mounts.emplace_back(usb_mount);
        }
        write_prop_aay(w, "MountPoints", mounts);
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
    }

    if (include_second_usb) {
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/sdb2").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kBlockIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_ay(w, "Device", "/dev/sdb2");
        write_prop_u64(w, "Size", 8000000000ULL);
        write_prop_string(w, "IdUsage", "filesystem");
        write_prop_string(w, "IdLabel", "BACKUP");
        write_prop_path(w, "Drive", "/org/freedesktop/UDisks2/drives/usb0");
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kFsIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_aay(w, "MountPoints", {"/run/media/test/BACKUP"});
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
    }

    REQUIRE(w.close().has_value());
}

// Fake org.freedesktop.UDisks2 service running on EventLoop + DbusLoop over a private bus.
struct FakeUdisksService {
    std::unique_ptr<dbus::Connection> conn;
    std::unique_ptr<DbusLoop> bus;
    bool name_owned{false};

    bool include_second_usb{false};
    std::string usb_mount;
    int managed_reads{0};

    std::string mount_error_name;
    std::string mount_error_message;
    std::string power_off_error_name;
    std::string power_off_error_message;
    bool delay_mount_reply{false};
    bool delay_unmount_reply{false};
    bool hold_loop_probe{false};

    bool loop_fd_received{false};
    bool loop_fd_read_only{false};
    bool loop_opt_read_only{false};
    bool loop_opt_no_part_scan{false};
    dev_t loop_fd_dev{0};
    ino_t loop_fd_ino{0};
    std::string loop_fd_contents;
    int loop_mount_attempts{0};
    int loop_autoclear_calls{0};
    int mount_calls{0};
    int unmount_calls{0};
    int power_off_calls{0};

    FakeUdisksService(EventLoop& loop, const dbus::Address& address) {
        auto created = dbus::Connection::connect(address);
        REQUIRE(created.has_value());
        conn = std::move(*created);

        dbus::Writer body;
        REQUIRE(body.string(kUdisksService).has_value());
        REQUIRE(body.uint32(0).has_value());
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        REQUIRE(conn->call(params, body,
                           [this](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               REQUIRE(reply.has_value());
                               dbus::Reader r = reply->reader();
                               const auto code = r.uint32();
                               REQUIRE(code.has_value());
                               REQUIRE(*code == 1U);  // DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER
                               name_owned = true;
                           })
                    .has_value());
        REQUIRE(dbus::run_until(
            *conn, [this] { return name_owned; }, dbus::Connection::Clock::now() + 5s));
        conn->set_method_call_handler(
            [this](dbus::ReceivedMessage msg) { on_call(std::move(msg)); });
        bus = std::make_unique<DbusLoop>(loop, *conn, "fake-udisks");
    }

    void emit_change_signal() const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kUdisksRoot;
        hdr.interface = kObjectManagerIface;
        hdr.member = "InterfacesAdded";
        dbus::Writer body;
        REQUIRE(body.object_path("/org/freedesktop/UDisks2/block_devices/sdb2").has_value());
        REQUIRE(body.open_array("{sa{sv}}").has_value());
        REQUIRE(body.close().has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void reply_error(const dbus::ReceivedMessage& call, std::string_view name,
                     std::string_view message) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        hdr.error_name = name;
        dbus::Writer body;
        REQUIRE(body.string(message).has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void reply_ok(const dbus::ReceivedMessage& call, const dbus::Writer& body) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void reply_empty(const dbus::ReceivedMessage& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void on_call(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if (h.interface == kObjectManagerIface && h.member == "GetManagedObjects") {
            ++managed_reads;
            dbus::Writer body;
            write_managed_objects_body(body, true, include_second_usb, usb_mount);
            reply_ok(msg, body);
            return;
        }
        if (h.interface == kFsIface && h.member == "Mount") {
            if (h.path == "/org/freedesktop/UDisks2/block_devices/loop0") {
                ++loop_mount_attempts;
                if (hold_loop_probe || loop_mount_attempts == 1) {
                    reply_error(msg, "org.freedesktop.DBus.Error.UnknownInterface",
                                "probing filesystem");
                    return;
                }
                dbus::Writer body;
                REQUIRE(body.string("/run/media/test/ISO").has_value());
                reply_ok(msg, body);
                return;
            }
            if (delay_mount_reply) {
                ++mount_calls;
                return;  // intentionally left unanswered
            }
            ++mount_calls;
            if (!mount_error_name.empty()) {
                reply_error(msg, mount_error_name, mount_error_message);
                return;
            }
            dbus::Writer body;
            REQUIRE(body.string("/run/media/test/USBSTICK").has_value());
            reply_ok(msg, body);
            return;
        }
        if (h.interface == kFsIface && h.member == "Unmount") {
            ++unmount_calls;
            if (delay_unmount_reply) {
                return;  // intentionally left unanswered
            }
            reply_empty(msg);
            return;
        }
        if (h.interface == kDriveIface && (h.member == "PowerOff" || h.member == "Eject")) {
            ++power_off_calls;
            if (!power_off_error_name.empty()) {
                reply_error(msg, power_off_error_name, power_off_error_message);
                return;
            }
            reply_empty(msg);
            return;
        }
        if (h.path == kUdisksManagerPath && h.interface == kManagerIface &&
            h.member == "LoopSetup") {
            REQUIRE(h.signature == "ha{sv}");
            dbus::Reader reader = msg.reader();
            const auto fd_idx = reader.unix_fd();
            REQUIRE(fd_idx.has_value());
            REQUIRE(*fd_idx < msg.fds.size());
            const int received_fd = msg.fds[*fd_idx].get();
            loop_fd_received = true;
            const int flags = ::fcntl(received_fd, F_GETFL, 0);
            REQUIRE(flags >= 0);
            loop_fd_read_only = (static_cast<unsigned>(flags) & static_cast<unsigned>(O_ACCMODE)) ==
                                static_cast<unsigned>(O_RDONLY);
            struct stat st{};
            REQUIRE(::fstat(received_fd, &st) == 0);
            loop_fd_dev = st.st_dev;
            loop_fd_ino = st.st_ino;
            std::array<char, 64> buf{};
            const ssize_t got = ::pread(received_fd, buf.data(), buf.size(), 0);
            REQUIRE(got > 0);
            loop_fd_contents.assign(buf.data(), static_cast<std::size_t>(got));

            const auto opts_ok = dbus::read_properties(
                reader,
                [this](std::string_view key,
                       dbus::VariantReader& val) -> std::expected<void, dbus::Error> {
                    if (key == "read-only") {
                        if (const auto r = val.read_bool(loop_opt_read_only); !r) {
                            return std::unexpected(r.error());
                        }
                    } else if (key == "no-part-scan") {
                        if (const auto r = val.read_bool(loop_opt_no_part_scan); !r) {
                            return std::unexpected(r.error());
                        }
                    }
                    return {};
                });
            REQUIRE(opts_ok.has_value());
            REQUIRE(reader.finish().has_value());

            dbus::Writer body;
            REQUIRE(body.object_path("/org/freedesktop/UDisks2/block_devices/loop0").has_value());
            reply_ok(msg, body);
            return;
        }
        if (h.interface == kLoopIface && h.member == "SetAutoclear") {
            ++loop_autoclear_calls;
            reply_empty(msg);
            return;
        }
        if (h.interface == kLoopIface && h.member == "Delete") {
            reply_empty(msg);
            return;
        }
        reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod", "unexpected call");
    }
};

// Fake org.freedesktop.portal.Desktop service running on its own thread so DesktopPortal's
// synchronous startup wait (run_until) can talk to it cleanly.
class FakePortalService {
public:
    struct PendingSignal {
        std::string space;
        std::string key;
        std::string variant_sig;
        std::uint32_t u32_val{0};
        std::array<double, 3> rgb_val{};
        std::string str_val;
    };

    FakePortalService(const dbus::Address& address, std::uint32_t initial_scheme,
                      std::array<double, 3> initial_accent, bool hold_read_all = false)
        : scheme_{initial_scheme}, accent_{initial_accent}, hold_read_all_{hold_read_all} {
        std::array<int, 2> wake{-1, -1};
        REQUIRE(::pipe2(wake.data(), O_CLOEXEC | O_NONBLOCK) == 0);
        wake_read_ = dbus::UniqueFd{wake[0]};
        wake_write_ = dbus::UniqueFd{wake[1]};

        thread_ = std::thread([this, address] { run(address); });

        {
            std::unique_lock lock{mu_};
            cv_.wait(lock, [this] { return ready_ || failed_; });
        }
        if (!ready_) {
            stop();
        }
        REQUIRE(ready_);
    }

    ~FakePortalService() { stop(); }

    FakePortalService(const FakePortalService&) = delete;
    FakePortalService& operator=(const FakePortalService&) = delete;
    FakePortalService(FakePortalService&&) = delete;
    FakePortalService& operator=(FakePortalService&&) = delete;

    void emit_signal(PendingSignal sig) {
        {
            const std::scoped_lock lock{mu_};
            outgoing_signals_.push_back(std::move(sig));
        }
        wake_thread();
    }

    void release_read_all() {
        {
            const std::scoped_lock lock{mu_};
            hold_read_all_ = false;
        }
        wake_thread();
    }

    void stop() {
        {
            const std::scoped_lock lock{mu_};
            stop_ = true;
        }
        wake_thread();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void wake_thread() const {
        const char byte = 1;
        [[maybe_unused]] const ssize_t rc = ::write(wake_write_.get(), &byte, 1);
    }

    static void send_signal(dbus::Connection& conn, const PendingSignal& sig) {
        dbus::Writer body;
        if (!body.string(sig.space) || !body.string(sig.key) ||
            !body.open_variant(sig.variant_sig)) {
            return;
        }
        if (sig.variant_sig == "u") {
            if (!body.uint32(sig.u32_val)) {
                return;
            }
        } else if (sig.variant_sig == "(ddd)") {
            if (!body.open_struct() || !body.float64(sig.rgb_val[0]) ||
                !body.float64(sig.rgb_val[1]) || !body.float64(sig.rgb_val[2]) || !body.close()) {
                return;
            }
        } else if (sig.variant_sig == "s") {
            if (!body.string(sig.str_val)) {
                return;
            }
        }
        if (!body.close()) {
            return;
        }
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kPortalPath;
        hdr.interface = kSettingsIface;
        hdr.member = "SettingChanged";
        [[maybe_unused]] const auto sent = conn.send(hdr, body);
    }

    void send_read_all_reply(dbus::Connection& conn, std::uint32_t serial,
                             std::string_view sender) const {
        dbus::Writer body;
        if (!body.open_array("{sa{sv}}") || !body.open_dict_entry() ||
            !body.string(kAppearanceNs) || !body.open_array("{sv}")) {
            return;
        }
        if (!body.open_dict_entry() || !body.string("color-scheme") || !body.open_variant("u") ||
            !body.uint32(scheme_) || !body.close() || !body.close()) {
            return;
        }
        if (!body.open_dict_entry() || !body.string("accent-color") ||
            !body.open_variant("(ddd)") || !body.open_struct() || !body.float64(accent_[0]) ||
            !body.float64(accent_[1]) || !body.float64(accent_[2]) || !body.close() ||
            !body.close() || !body.close()) {
            return;
        }
        if (!body.close() || !body.close() || !body.close()) {
            return;
        }
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = serial;
        hdr.destination = sender;
        [[maybe_unused]] const auto sent = conn.send(hdr, body);
    }

    void run(const dbus::Address& address) {
        auto created = dbus::Connection::connect(address);
        if (!created) {
            const std::scoped_lock lock{mu_};
            failed_ = true;
            cv_.notify_one();
            return;
        }
        dbus::Connection& conn = **created;
        conn.set_method_call_handler([this, &conn](dbus::ReceivedMessage msg) {
            const dbus::Header& h = msg.header();
            if (h.interface == kSettingsIface && h.member == "ReadAll") {
                bool held = false;
                {
                    const std::scoped_lock lock{mu_};
                    held = hold_read_all_;
                    if (held) {
                        held_read_alls_.emplace_back(h.serial, std::string{h.sender});
                    }
                }
                if (held) {
                    return;
                }
                send_read_all_reply(conn, h.serial, h.sender);
                return;
            }
            dbus::Header hdr{};
            hdr.type = dbus::MessageType::error;
            hdr.reply_serial = h.serial;
            hdr.destination = h.sender;
            hdr.error_name = "org.freedesktop.DBus.Error.UnknownMethod";
            [[maybe_unused]] const auto sent = conn.send(hdr);
        });

        dbus::Writer req_body;
        if (!req_body.string(kPortalService) || !req_body.uint32(0)) {
            const std::scoped_lock lock{mu_};
            failed_ = true;
            cv_.notify_one();
            return;
        }
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        if (!conn.call(params, req_body,
                       [this](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                           bool ok = false;
                           if (reply) {
                               dbus::Reader r = reply->reader();
                               const auto code = r.uint32();
                               ok = code.has_value() && *code == 1U;
                           }
                           const std::scoped_lock lock{mu_};
                           if (ok) {
                               ready_ = true;
                           } else {
                               failed_ = true;
                           }
                           cv_.notify_one();
                       })) {
            const std::scoped_lock lock{mu_};
            failed_ = true;
            cv_.notify_one();
            return;
        }

        while (true) {
            std::deque<PendingSignal> to_send;
            std::deque<std::pair<std::uint32_t, std::string>> to_reply;
            {
                const std::scoped_lock lock{mu_};
                if (stop_) {
                    return;
                }
                to_send.swap(outgoing_signals_);
                if (!hold_read_all_) {
                    to_reply.swap(held_read_alls_);
                }
            }
            for (const auto& [serial, sender] : to_reply) {
                send_read_all_reply(conn, serial, sender);
            }
            for (const PendingSignal& sig : to_send) {
                send_signal(conn, sig);
            }
            if (conn.lost() || conn.fd() < 0) {
                const std::scoped_lock lock{mu_};
                if (!ready_) {
                    failed_ = true;
                    cv_.notify_one();
                }
                return;
            }

            auto mask = static_cast<unsigned>(POLLIN);
            if (conn.wants_write()) {
                mask |= static_cast<unsigned>(POLLOUT);
            }
            std::array<pollfd, 2> pfds{{
                {.fd = conn.fd(), .events = static_cast<short>(mask), .revents = 0},
                {.fd = wake_read_.get(), .events = POLLIN, .revents = 0},
            }};
            const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
            if (rc < 0 && errno == EINTR) {
                continue;
            }
            if (rc > 0) {
                if ((static_cast<unsigned>(pfds[1].revents) & static_cast<unsigned>(POLLIN)) !=
                    0U) {
                    std::array<char, 64> drain{};
                    while (::read(wake_read_.get(), drain.data(), drain.size()) > 0) {
                    }
                }
                const auto rev = static_cast<unsigned>(pfds[0].revents);
                if ((rev & static_cast<unsigned>(POLLOUT)) != 0U) {
                    conn.on_writable();
                }
                const unsigned read_mask =
                    static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                    static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLNVAL);
                if (!conn.lost() && (rev & read_mask) != 0U) {
                    conn.on_readable();
                }
            }
            conn.on_timeout();
        }
    }

    std::uint32_t scheme_{0};
    std::array<double, 3> accent_{};
    bool hold_read_all_{false};
    dbus::UniqueFd wake_read_;
    dbus::UniqueFd wake_write_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool ready_{false};
    bool failed_{false};
    bool stop_{false};
    std::deque<PendingSignal> outgoing_signals_;
    std::deque<std::pair<std::uint32_t, std::string>> held_read_alls_;
    std::thread thread_;
};

}  // namespace

TEST_CASE("dbus clients: parse_managed_objects handles full objects, wrong types, and errors") {
    SUBCASE("Block, Filesystem, Drive, Loop, and unknown interface") {
        dbus::Writer w;
        REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());

        // Object 1: Block + Filesystem + Loop + unknown interface
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/loop0").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kBlockIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_ay(w, "Device", "/dev/loop0");
        write_prop_u64(w, "Size", 700000000ULL);
        write_prop_string(w, "IdUsage", "filesystem");
        write_prop_string(w, "IdLabel", "NIXOS_ISO");
        write_prop_string(w, "IdUUID", "2026-12-17");
        write_prop_bool(w, "HintIgnore", false);
        write_prop_bool(w, "HintSystem", true);
        write_prop_path(w, "Drive", "/");
        write_prop_bool(w, "ReadOnly", true);
        write_prop_u32(w, "UnknownProp", 42);
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kFsIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_aay(w, "MountPoints", {"/run/media/me/NIXOS_ISO", "/mnt/iso"});
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kLoopIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_ay(w, "BackingFile", "/home/me/nixos.iso");
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string("org.freedesktop.UDisks2.UnknownExtra").has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "Foo", "bar");
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        // Object 2: Drive only
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/drives/usb0").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kDriveIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_bool(w, "Removable", true);
        write_prop_bool(w, "Ejectable", true);
        write_prop_bool(w, "CanPowerOff", true);
        write_prop_string(w, "ConnectionBus", "usb");
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());

        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());

        const auto parsed = nordend::platform::parse_managed_objects(*view);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->size() == 2);

        const UdisksObject& loop_obj = (*parsed)[0];
        CHECK(loop_obj.path == "/org/freedesktop/UDisks2/block_devices/loop0");
        CHECK(loop_obj.block);
        CHECK(loop_obj.device == "/dev/loop0");
        CHECK(loop_obj.size == 700000000ULL);
        CHECK(loop_obj.id_usage == "filesystem");
        CHECK(loop_obj.id_label == "NIXOS_ISO");
        CHECK(loop_obj.id_uuid == "2026-12-17");
        CHECK_FALSE(loop_obj.hint_ignore);
        CHECK(loop_obj.hint_system);
        CHECK(loop_obj.drive == "/");
        CHECK(loop_obj.read_only);
        CHECK(loop_obj.filesystem);
        REQUIRE(loop_obj.mount_points.size() == 2);
        CHECK(loop_obj.mount_points[0] == "/run/media/me/NIXOS_ISO");
        CHECK(loop_obj.mount_points[1] == "/mnt/iso");
        CHECK(loop_obj.loop);
        CHECK(loop_obj.backing_file == "/home/me/nixos.iso");
        CHECK_FALSE(loop_obj.drive_interface);

        const UdisksObject& drive_obj = (*parsed)[1];
        CHECK(drive_obj.path == "/org/freedesktop/UDisks2/drives/usb0");
        CHECK_FALSE(drive_obj.block);
        CHECK(drive_obj.drive_interface);
        CHECK(drive_obj.removable);
        CHECK(drive_obj.ejectable);
        CHECK(drive_obj.can_power_off);
        CHECK(drive_obj.connection_bus == "usb");
    }

    SUBCASE("wrong variant types fall back to defaults and missing interfaces are fine") {
        dbus::Writer w;
        REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/bad").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kBlockIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "Device", "/dev/wrong");  // expects ay
        write_prop_u32(w, "Size", 99);                 // expects t
        write_prop_bool(w, "IdLabel", true);           // expects s
        write_prop_string(w, "Drive", "/not/a/path");  // expects o -> stays "/"
        write_prop_u32(w, "ReadOnly", 1);              // expects b
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kFsIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "MountPoints", "/mnt/wrong");  // expects aay
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        // Object with no interfaces at all
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/empty").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());

        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());

        const auto parsed = nordend::platform::parse_managed_objects(*view);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->size() == 2);
        CHECK((*parsed)[0].block);
        CHECK((*parsed)[0].device.empty());
        CHECK((*parsed)[0].size == 0);
        CHECK((*parsed)[0].id_label.empty());
        CHECK((*parsed)[0].drive == "/");
        CHECK_FALSE((*parsed)[0].read_only);
        CHECK((*parsed)[0].filesystem);
        CHECK((*parsed)[0].mount_points.empty());

        CHECK((*parsed)[1].path == "/org/freedesktop/UDisks2/empty");
        CHECK_FALSE((*parsed)[1].block);
        CHECK_FALSE((*parsed)[1].filesystem);
    }

    SUBCASE("wrong signature or corrupted body is rejected") {
        dbus::Writer wrong_sig;
        REQUIRE(wrong_sig.string("not a dict").has_value());
        const dbus::Message wrong_msg = build_reply_message(wrong_sig);
        const auto wrong_view = dbus::parse_message(wrong_msg.bytes);
        REQUIRE(wrong_view.has_value());
        CHECK_FALSE(nordend::platform::parse_managed_objects(*wrong_view).has_value());

        dbus::Writer valid;
        write_managed_objects_body(valid, true, false, "/mnt/x");
        dbus::Message broken = build_reply_message(valid);
        const auto view = dbus::parse_message(broken.bytes);
        REQUIRE(view.has_value());
        dbus::MessageView truncated = *view;
        truncated.body = truncated.body.subspan(0, truncated.body.size() / 2);
        CHECK_FALSE(nordend::platform::parse_managed_objects(truncated).has_value());
    }

    SUBCASE("interior NUL in ay path is truncated at the first NUL") {
        dbus::Writer w;
        REQUIRE(w.open_array("{oa{sa{sv}}}").has_value());
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.object_path("/org/freedesktop/UDisks2/block_devices/nul").has_value());
        REQUIRE(w.open_array("{sa{sv}}").has_value());
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kBlockIface).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_ay(w, "Device", std::string_view{"/dev/sdb1\0/evil", 15});
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto parsed = nordend::platform::parse_managed_objects(*view);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->size() == 1);
        CHECK((*parsed)[0].device == "/dev/sdb1");
    }

    SUBCASE("read_properties rejects empty arrays of non-a{sv} types") {
        dbus::Writer empty_as;
        REQUIRE(empty_as.open_array("s").has_value());
        REQUIRE(empty_as.close().has_value());
        const dbus::Message msg_as = build_reply_message(empty_as);
        const auto view_as = dbus::parse_message(msg_as.bytes);
        REQUIRE(view_as.has_value());
        dbus::Reader reader_as = view_as->reader();
        CHECK_FALSE(dbus::read_properties(reader_as, [](std::string_view, dbus::VariantReader&) {
                        return std::expected<void, dbus::Error>{};
                    }).has_value());

        dbus::Writer empty_asu;
        REQUIRE(empty_asu.open_array("{su}").has_value());
        REQUIRE(empty_asu.close().has_value());
        const dbus::Message msg_asu = build_reply_message(empty_asu);
        const auto view_asu = dbus::parse_message(msg_asu.bytes);
        REQUIRE(view_asu.has_value());
        dbus::Reader reader_asu = view_asu->reader();
        CHECK_FALSE(dbus::read_properties(reader_asu, [](std::string_view, dbus::VariantReader&) {
                        return std::expected<void, dbus::Error>{};
                    }).has_value());

        dbus::Writer empty_asv;
        REQUIRE(empty_asv.open_array("{sv}").has_value());
        REQUIRE(empty_asv.close().has_value());
        const dbus::Message msg_asv = build_reply_message(empty_asv);
        const auto view_asv = dbus::parse_message(msg_asv.bytes);
        REQUIRE(view_asv.has_value());
        dbus::Reader reader_asv = view_asv->reader();
        CHECK(dbus::read_properties(reader_asv, [](std::string_view, dbus::VariantReader&) {
                  return std::expected<void, dbus::Error>{};
              }).has_value());
        CHECK(reader_asv.finish().has_value());
    }
}

TEST_CASE("dbus clients: portal ReadAll and SettingChanged parsers") {
    SUBCASE("ReadAll valid values, unknown namespaces/keys, and out-of-range accent") {
        dbus::Writer w;
        REQUIRE(w.open_array("{sa{sv}}").has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string("org.other.namespace").has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_u32(w, "color-scheme", 2);
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kAppearanceNs).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_u32(w, "color-scheme", 1);
        write_prop_rgb(w, "accent-color", {0.25, 0.5, 0.75});
        write_prop_u32(w, "contrast", 1);
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        REQUIRE(w.close().has_value());

        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto parsed = nordend::platform::parse_portal_read_all(*view);
        REQUIRE(parsed.has_value());
        CHECK(parsed->has_color_scheme);
        CHECK(parsed->color_scheme == 1);
        CHECK(parsed->has_accent_color);
        CHECK(parsed->accent_color == std::array{0.25, 0.5, 0.75});

        const Appearance out_of_range =
            nordend::platform::appearance_from(parsed->color_scheme, std::array{1.5, 0.2, 0.2});
        CHECK(out_of_range.dark);
        CHECK_FALSE(out_of_range.accent.has_value());
    }

    SUBCASE("ReadAll ignores wrong types and rejects malformed structure") {
        dbus::Writer w;
        REQUIRE(w.open_array("{sa{sv}}").has_value());
        REQUIRE(w.open_dict_entry().has_value());
        REQUIRE(w.string(kAppearanceNs).has_value());
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "color-scheme", "dark");
        write_prop_string(w, "accent-color", "#ff0000");
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());
        REQUIRE(w.close().has_value());

        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto parsed = nordend::platform::parse_portal_read_all(*view);
        REQUIRE(parsed.has_value());
        CHECK_FALSE(parsed->has_color_scheme);
        CHECK_FALSE(parsed->has_accent_color);

        dbus::Writer bad_sig;
        REQUIRE(bad_sig.uint32(1).has_value());
        const dbus::Message bad_msg = build_reply_message(bad_sig);
        const auto bad_view = dbus::parse_message(bad_msg.bytes);
        REQUIRE(bad_view.has_value());
        CHECK_FALSE(nordend::platform::parse_portal_read_all(*bad_view).has_value());
    }

    SUBCASE("SettingChanged valid types, wrong types, and out-of-range accent") {
        {
            dbus::Writer w;
            REQUIRE(w.string(kAppearanceNs).has_value());
            REQUIRE(w.string("color-scheme").has_value());
            REQUIRE(w.open_variant("u").has_value());
            REQUIRE(w.uint32(1).has_value());
            REQUIRE(w.close().has_value());
            const dbus::Message msg =
                build_signal_message(kPortalPath, kSettingsIface, "SettingChanged", w);
            const auto view = dbus::parse_message(msg.bytes);
            REQUIRE(view.has_value());
            const auto change = nordend::platform::parse_portal_setting_changed(*view);
            REQUIRE(change.has_value());
            CHECK(change->kind == PortalSettingKind::color_scheme);
            CHECK(change->color_scheme == 1);
        }

        {
            dbus::Writer w;
            REQUIRE(w.string(kAppearanceNs).has_value());
            REQUIRE(w.string("accent-color").has_value());
            REQUIRE(w.open_variant("(ddd)").has_value());
            REQUIRE(w.open_struct().has_value());
            REQUIRE(w.float64(-0.1).has_value());
            REQUIRE(w.float64(0.5).has_value());
            REQUIRE(w.float64(1.2).has_value());
            REQUIRE(w.close().has_value());
            REQUIRE(w.close().has_value());
            const dbus::Message msg =
                build_signal_message(kPortalPath, kSettingsIface, "SettingChanged", w);
            const auto view = dbus::parse_message(msg.bytes);
            REQUIRE(view.has_value());
            const auto change = nordend::platform::parse_portal_setting_changed(*view);
            REQUIRE(change.has_value());
            CHECK(change->kind == PortalSettingKind::accent_color);
            const Appearance app = nordend::platform::appearance_from(1, change->accent_color);
            CHECK_FALSE(app.accent.has_value());
        }

        {
            dbus::Writer w;
            REQUIRE(w.string(kAppearanceNs).has_value());
            REQUIRE(w.string("color-scheme").has_value());
            REQUIRE(w.open_variant("s").has_value());
            REQUIRE(w.string("dark").has_value());
            REQUIRE(w.close().has_value());
            const dbus::Message msg =
                build_signal_message(kPortalPath, kSettingsIface, "SettingChanged", w);
            const auto view = dbus::parse_message(msg.bytes);
            REQUIRE(view.has_value());
            const auto change = nordend::platform::parse_portal_setting_changed(*view);
            REQUIRE(change.has_value());
            CHECK(change->kind == PortalSettingKind::ignored);
        }

        {
            dbus::Writer w;
            REQUIRE(w.string(kAppearanceNs).has_value());
            REQUIRE(w.string("accent-color").has_value());
            REQUIRE(w.open_variant("(dd)").has_value());
            REQUIRE(w.open_struct().has_value());
            REQUIRE(w.float64(0.1).has_value());
            REQUIRE(w.float64(0.2).has_value());
            REQUIRE(w.close().has_value());
            REQUIRE(w.close().has_value());
            const dbus::Message msg =
                build_signal_message(kPortalPath, kSettingsIface, "SettingChanged", w);
            const auto view = dbus::parse_message(msg.bytes);
            REQUIRE(view.has_value());
            const auto change = nordend::platform::parse_portal_setting_changed(*view);
            REQUIRE(change.has_value());
            CHECK(change->kind == PortalSettingKind::ignored);
        }

        {
            dbus::Writer bad;
            REQUIRE(bad.string(kAppearanceNs).has_value());
            REQUIRE(bad.string("color-scheme").has_value());
            const dbus::Message msg =
                build_signal_message(kPortalPath, kSettingsIface, "SettingChanged", bad);
            const auto view = dbus::parse_message(msg.bytes);
            REQUIRE(view.has_value());
            CHECK_FALSE(nordend::platform::parse_portal_setting_changed(*view).has_value());
        }
    }
}

TEST_CASE("dbus clients: run_until handles immediate done, deadline expiry, and disconnect") {
    auto make_pair = [] -> std::array<dbus::UniqueFd, 2> {
        std::array<int, 2> sv{-1, -1};
        const int type = static_cast<int>(static_cast<unsigned>(SOCK_STREAM) |
                                          static_cast<unsigned>(SOCK_CLOEXEC) |
                                          static_cast<unsigned>(SOCK_NONBLOCK));
        REQUIRE(::socketpair(AF_UNIX, type, 0, sv.data()) == 0);
        return {dbus::UniqueFd{sv[0]}, dbus::UniqueFd{sv[1]}};
    };

    SUBCASE("done immediately returns true without blocking") {
        auto [client_fd, peer_fd] = make_pair();
        auto conn = dbus::Connection::from_fd(std::move(client_fd));
        REQUIRE(conn.has_value());
        const auto past = dbus::Connection::Clock::now() - 1s;
        CHECK(dbus::run_until(**conn, [] { return true; }, past));
    }

    SUBCASE("deadline elapses returns false") {
        auto [client_fd, peer_fd] = make_pair();
        dbus::ConnectionOptions opts;
        opts.handshake_timeout = 5s;
        auto conn = dbus::Connection::from_fd(std::move(client_fd), opts);
        REQUIRE(conn.has_value());
        const auto start = dbus::Connection::Clock::now();
        const bool ok = dbus::run_until(**conn, [] { return false; }, start + 30ms);
        CHECK_FALSE(ok);
        CHECK(dbus::Connection::Clock::now() - start >= 25ms);
        CHECK_FALSE((*conn)->lost());
    }

    SUBCASE("peer disconnect returns false promptly without waiting for deadline") {
        auto [client_fd, peer_fd] = make_pair();
        auto conn = dbus::Connection::from_fd(std::move(client_fd));
        REQUIRE(conn.has_value());
        peer_fd.reset();
        const auto start = dbus::Connection::Clock::now();
        const bool ok = dbus::run_until(**conn, [] { return false; }, start + 5s);
        CHECK_FALSE(ok);
        CHECK((*conn)->lost());
        CHECK(dbus::Connection::Clock::now() - start < 500ms);
    }
}

TEST_CASE("dbus clients: Udisks on private dbus-daemon with fake service and fd leak check") {
    const int fds_before = count_open_fds();
    {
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
        auto service = std::make_unique<FakeUdisksService>(loop, *address);

        int changes = 0;
        auto udisks = std::make_unique<Udisks>(loop, [&changes] { ++changes; }, *address);
        REQUIRE(udisks->available());
        REQUIRE(run_loop_until(loop, [&] { return changes >= 1; }));
        REQUIRE(udisks->volumes().size() == 1);
        CHECK(udisks->volumes()[0].name == "USBSTICK");
        CHECK(udisks->volumes()[0].external);
        CHECK(udisks->volumes()[0].object == "/org/freedesktop/UDisks2/block_devices/sdb1");

        // Signal from fake udisks2 triggers a re-read after kSettle.
        service->include_second_usb = true;
        service->emit_change_signal();
        REQUIRE(run_loop_until(loop, [&] { return udisks->volumes().size() == 2; }));
        CHECK(changes >= 2);

        // Mount OK
        {
            bool done = false;
            std::filesystem::path where;
            std::string err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path& p, const std::string& e) {
                              where = p;
                              err = e;
                              done = true;
                          });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK(err.empty());
            CHECK(where == "/run/media/test/USBSTICK");
        }

        // Mount DeviceBusy -> "in use"
        {
            service->mount_error_name = "org.freedesktop.UDisks2.Error.DeviceBusy";
            service->mount_error_message = "Device /dev/sdb1 is busy";
            bool done = false;
            std::string err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string& e) {
                              err = e;
                              done = true;
                          });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK(err == "in use");
        }

        // Mount NotAuthorized -> "not allowed"
        {
            service->mount_error_name = "org.freedesktop.UDisks2.Error.NotAuthorized";
            service->mount_error_message = "Not authorized to perform operation";
            bool done = false;
            std::string err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string& e) {
                              err = e;
                              done = true;
                          });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK(err == "not allowed");
            service->mount_error_name.clear();
            service->mount_error_message.clear();
        }

        // LoopSetup receives an O_RDONLY fd pointing at our image file, retries Mount, sets
        // autoclear.
        {
            const std::filesystem::path iso = dir.path / "sample.iso";
            const std::string payload = "ISO9660-TEST-DATA";
            {
                std::ofstream out{iso, std::ios::binary};
                out << payload;
            }
            struct stat expected_stat{};
            REQUIRE(::stat(iso.c_str(), &expected_stat) == 0);

            bool done = false;
            std::filesystem::path where;
            std::string err;
            udisks->mount_image(iso, [&](const std::filesystem::path& p, const std::string& e) {
                where = p;
                err = e;
                done = true;
            });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK(err.empty());
            CHECK(where == "/run/media/test/ISO");
            CHECK(service->loop_fd_received);
            CHECK(service->loop_fd_read_only);
            CHECK(service->loop_opt_read_only);
            CHECK(service->loop_opt_no_part_scan);
            CHECK(service->loop_fd_dev == expected_stat.st_dev);
            CHECK(service->loop_fd_ino == expected_stat.st_ino);
            CHECK(service->loop_fd_contents == payload);
            CHECK(service->loop_mount_attempts == 2);
            REQUIRE(run_loop_until(loop, [&] { return service->loop_autoclear_calls == 1; }));
        }

        // Eject unmounts mounted volumes on the same drive, then calls PowerOff.
        {
            bool done = false;
            std::string err;
            udisks->eject("/org/freedesktop/UDisks2/block_devices/sdb2", [&](const std::string& e) {
                err = e;
                done = true;
            });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK(err.empty());
            CHECK(service->unmount_calls == 1);
            CHECK(service->power_off_calls == 1);
        }

        // Destroying Udisks while a call and settle timer are pending must not invoke callbacks.
        {
            service->delay_mount_reply = true;
            int late_calls = 0;
            auto doomed = std::make_unique<Udisks>(loop, [&] { ++late_calls; }, *address);
            REQUIRE(run_loop_until(loop, [&] { return !doomed->volumes().empty(); }));
            late_calls = 0;
            doomed->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string&) { ++late_calls; });
            service->emit_change_signal();
            doomed.reset();
            const auto stop = loop.add_timer(200ms, 0ms, [&] { loop.quit(); });
            loop.run();
            loop.remove(stop);
            CHECK(late_calls == 0);
            service->delay_mount_reply = false;
        }

        // Destroying Udisks from inside its own changed() callback must not UAF.
        {
            std::unique_ptr<Udisks> self_destroying;
            bool destroyed_in_callback = false;
            std::string captured_after;
            self_destroying = std::make_unique<Udisks>(
                loop,
                [&, tag = std::string{"still-valid"}] {
                    self_destroying.reset();
                    captured_after = tag;
                    destroyed_in_callback = true;
                },
                *address);
            REQUIRE(run_loop_until(loop, [&] { return destroyed_in_callback; }));
            CHECK(self_destroying == nullptr);
            CHECK(captured_after == "still-valid");
        }

        // Service disappearance: calls fail cleanly with an error.
        service.reset();
        {
            bool done = false;
            std::string err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string& e) {
                              err = e;
                              done = true;
                          });
            REQUIRE(run_loop_until(loop, [&] { return done; }));
            CHECK_FALSE(err.empty());
        }

        // Bus disappearance: an in-flight call gets an error (never silence), available() becomes
        // false, and later calls immediately report an error.
        {
            auto silent_service = std::make_unique<FakeUdisksService>(loop, *address);
            silent_service->delay_mount_reply = true;
            bool in_flight_done = false;
            std::string in_flight_err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string& e) {
                              in_flight_err = e;
                              in_flight_done = true;
                          });
            const auto settle_send = loop.add_timer(20ms, 0ms, [&] { loop.quit(); });
            loop.run();
            loop.remove(settle_send);
            CHECK_FALSE(in_flight_done);

            daemon.kill();
            REQUIRE(run_loop_until(loop, [&] { return in_flight_done && !udisks->available(); }));
            CHECK_FALSE(in_flight_err.empty());
            silent_service.reset();
        }
        {
            bool done = false;
            std::string err;
            udisks->mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                          [&](const std::filesystem::path&, const std::string& e) {
                              err = e;
                              done = true;
                          });
            CHECK(done);
            CHECK_FALSE(err.empty());
        }
        udisks.reset();
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}

TEST_CASE("dbus clients: DesktopPortal on private dbus-daemon (start, signal, absent, fd leaks)") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const auto address = dbus::parse_address("unix:path=" + socket.string());
        REQUIRE(address.has_value());

        // 1. No portal on the bus: unavailable immediately, without waiting 300 ms.
        {
            EventLoop loop;
            int changes = 0;
            const auto start = std::chrono::steady_clock::now();
            const DesktopPortal portal{loop, [&] { ++changes; }, *address};
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK_FALSE(portal.available());
            CHECK(changes == 0);
            CHECK(elapsed < 250ms);
        }

        // 2. Fake portal answers ReadAll on start, then sends SettingChanged signals.
        {
            FakePortalService service{*address, 1, {0.1, 0.2, 0.3}};
            EventLoop loop;
            int changes = 0;
            DesktopPortal portal{loop, [&] { ++changes; }, *address};
            REQUIRE(portal.available());
            CHECK(changes == 0);  // changed() is only for updates after start
            CHECK(portal.appearance().dark);
            CHECK(portal.appearance().accent ==
                  std::optional<std::array<double, 3>>{{0.1, 0.2, 0.3}});

            // Wrong-typed SettingChanged signals are ignored and leave appearance untouched.
            service.emit_signal({.space = std::string{kAppearanceNs},
                                 .key = "color-scheme",
                                 .variant_sig = "s",
                                 .u32_val = 0,
                                 .rgb_val = {},
                                 .str_val = "light"});
            service.emit_signal({.space = std::string{kAppearanceNs},
                                 .key = "accent-color",
                                 .variant_sig = "s",
                                 .u32_val = 0,
                                 .rgb_val = {},
                                 .str_val = "#ff0000"});
            // Valid SettingChanged switches to light mode.
            service.emit_signal({.space = std::string{kAppearanceNs},
                                 .key = "color-scheme",
                                 .variant_sig = "u",
                                 .u32_val = 2,
                                 .rgb_val = {},
                                 .str_val = {}});
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1; }));
            CHECK(changes == 1);
            CHECK_FALSE(portal.appearance().dark);
            CHECK(portal.appearance().accent ==
                  std::optional<std::array<double, 3>>{{0.1, 0.2, 0.3}});

            // Out-of-range accent clears accent.
            service.emit_signal({.space = std::string{kAppearanceNs},
                                 .key = "accent-color",
                                 .variant_sig = "(ddd)",
                                 .u32_val = 0,
                                 .rgb_val = {2.0, 2.0, 2.0},
                                 .str_val = {}});
            REQUIRE(run_loop_until(loop, [&] { return changes >= 2; }));
            CHECK_FALSE(portal.appearance().accent.has_value());
        }

        // 3. Slow ReadAll that misses kStartWait arrives later through DbusLoop and fires changed.
        {
            FakePortalService slow_service{*address, 1, {0.5, 0.5, 0.5}, /*hold_read_all=*/true};
            EventLoop loop;
            int changes = 0;
            DesktopPortal portal{loop, [&] { ++changes; }, *address};
            CHECK_FALSE(portal.available());
            CHECK(changes == 0);

            slow_service.release_read_all();
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1; }));
            CHECK(changes == 1);
            CHECK(portal.available());
            CHECK(portal.appearance().dark);
            CHECK(portal.appearance().accent ==
                  std::optional<std::array<double, 3>>{{0.5, 0.5, 0.5}});
        }

        // 4. Destroying DesktopPortal while a slow ReadAll is still in flight or from changed().
        {
            FakePortalService slow_service{*address, 1, {0.5, 0.5, 0.5}, /*hold_read_all=*/true};
            EventLoop loop;
            int changes = 0;
            auto portal = std::make_unique<DesktopPortal>(loop, [&] { ++changes; }, *address);
            CHECK_FALSE(portal->available());
            portal.reset();
            const auto stop = loop.add_timer(30ms, 0ms, [&] { loop.quit(); });
            loop.run();
            loop.remove(stop);
            CHECK(changes == 0);
        }
        {
            FakePortalService service{*address, 1, {0.1, 0.2, 0.3}};
            EventLoop loop;
            std::unique_ptr<DesktopPortal> self_destroying;
            bool destroyed_in_callback = false;
            std::string captured_after;
            self_destroying = std::make_unique<DesktopPortal>(
                loop,
                [&, tag = std::string{"still-valid"}] {
                    self_destroying.reset();
                    captured_after = tag;
                    destroyed_in_callback = true;
                },
                *address);
            REQUIRE(self_destroying->available());
            service.emit_signal({.space = std::string{kAppearanceNs},
                                 .key = "color-scheme",
                                 .variant_sig = "u",
                                 .u32_val = 2,
                                 .rgb_val = {},
                                 .str_val = {}});
            REQUIRE(run_loop_until(loop, [&] { return destroyed_in_callback; }));
            CHECK(self_destroying == nullptr);
            CHECK(captured_after == "still-valid");
        }
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}

TEST_CASE("dbus clients: bus_name_owner for owned, free, and unreachable bus") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const auto address = dbus::parse_address("unix:path=" + socket.string());
        REQUIRE(address.has_value());

        // Free name -> empty string
        CHECK(nordend::platform::bus_name_owner("org.nordend.FreeName", *address).empty());

        // Owned name -> our process comm name
        auto owner_conn = dbus::Connection::connect(*address);
        REQUIRE(owner_conn.has_value());
        dbus::Writer body;
        REQUIRE(body.string("org.nordend.OwnedTest").has_value());
        REQUIRE(body.uint32(0).has_value());
        bool owned = false;
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        REQUIRE((*owner_conn)
                    ->call(params, body,
                           [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               REQUIRE(reply.has_value());
                               owned = true;
                           })
                    .has_value());
        REQUIRE(dbus::run_until(
            **owner_conn, [&] { return owned; }, dbus::Connection::Clock::now() + 5s));

        const std::string found =
            nordend::platform::bus_name_owner("org.nordend.OwnedTest", *address);
        CHECK_FALSE(found.empty());
        const std::string self = read_self_comm();
        if (!self.empty()) {
            CHECK(found == self);
        }

        // Unreachable bus -> empty string
        const dbus::Address missing{
            .kind = dbus::AddressKind::unix_path,
            .target = (dir.path / "does-not-exist").string(),
            .guid = {},
        };
        CHECK(nordend::platform::bus_name_owner("org.nordend.OwnedTest", missing).empty());
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}

namespace {

constexpr std::string_view kSystemdService = "org.freedesktop.systemd1";
constexpr std::string_view kSystemdPath = "/org/freedesktop/systemd1";
constexpr std::string_view kSystemdManagerIface = "org.freedesktop.systemd1.Manager";
constexpr std::string_view kSystemdMountIface = "org.freedesktop.systemd1.Mount";
constexpr std::string_view kSystemdUnitIface = "org.freedesktop.systemd1.Unit";
constexpr std::string_view kPropertiesIface = "org.freedesktop.DBus.Properties";

void write_systemd_unit_tuple(dbus::Writer& w, std::string_view name, std::string_view path) {
    REQUIRE(w.open_struct().has_value());
    REQUIRE(w.string(name).has_value());
    REQUIRE(w.string("Mount unit").has_value());
    REQUIRE(w.string("loaded").has_value());
    REQUIRE(w.string("active").has_value());
    REQUIRE(w.string("mounted").has_value());
    REQUIRE(w.string("").has_value());
    REQUIRE(w.object_path(path).has_value());
    REQUIRE(w.uint32(0).has_value());
    REQUIRE(w.string("").has_value());
    REQUIRE(w.object_path("/").has_value());
    REQUIRE(w.close().has_value());
}

struct FakeSystemdUnit {
    std::string name;
    std::string path;
    std::string where;
    std::string what;
    std::string type;
    std::string options;
    std::string fragment_path;
};

struct FakeSystemdService {
    EventLoop& loop;
    std::unique_ptr<dbus::Connection> conn;
    std::unique_ptr<DbusLoop> bus;
    bool name_owned{false};

    bool already_subscribed{false};
    std::string subscribe_error_name;
    bool hang_calls{false};
    bool hang_get_all{false};
    std::string unknown_object_path;
    bool emit_signal_and_corrupt_get_all{false};
    nordend::core::EventLoop::SourceId corrupt_timer{0};
    int subscribe_calls{0};
    int list_calls{0};
    bool all_calls_no_auto_start{true};
    std::vector<FakeSystemdUnit> units;

    FakeSystemdService(EventLoop& event_loop, const dbus::Address& address) : loop{event_loop} {
        auto connected = dbus::Connection::connect(address);
        REQUIRE(connected.has_value());
        conn = std::move(*connected);

        dbus::Writer body;
        REQUIRE(body.string(kSystemdService).has_value());
        REQUIRE(body.uint32(0).has_value());
        const dbus::CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        REQUIRE(conn->call(params, body,
                           [this](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                               REQUIRE(reply.has_value());
                               dbus::Reader r = reply->reader();
                               const auto code = r.uint32();
                               REQUIRE(code.has_value());
                               REQUIRE(*code == 1U);
                               name_owned = true;
                           })
                    .has_value());
        REQUIRE(dbus::run_until(
            *conn, [this] { return name_owned; }, dbus::Connection::Clock::now() + 5s));
        conn->set_method_call_handler(
            [this](dbus::ReceivedMessage msg) { on_call(std::move(msg)); });
        bus = std::make_unique<DbusLoop>(loop, *conn, "fake-systemd");
    }

    ~FakeSystemdService() { loop.remove(corrupt_timer); }

    FakeSystemdService(const FakeSystemdService&) = delete;
    FakeSystemdService& operator=(const FakeSystemdService&) = delete;
    FakeSystemdService(FakeSystemdService&&) = delete;
    FakeSystemdService& operator=(FakeSystemdService&&) = delete;

    void reply_error(const dbus::ReceivedMessage& call, std::string_view name,
                     std::string_view message) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::error;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        hdr.error_name = name;
        dbus::Writer body;
        REQUIRE(body.string(message).has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void reply_ok(const dbus::ReceivedMessage& call, const dbus::Writer& body) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void reply_empty(const dbus::ReceivedMessage& call) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::method_return;
        hdr.reply_serial = call.header().serial;
        hdr.destination = call.header().sender;
        REQUIRE(conn->send(hdr).has_value());
        bus->sync();
    }

    void emit_unit_signal(std::string_view member, std::string_view unit_name,
                          std::string_view unit_path) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kSystemdPath;
        hdr.interface = kSystemdManagerIface;
        hdr.member = member;
        dbus::Writer body;
        REQUIRE(body.string(unit_name).has_value());
        REQUIRE(body.object_path(unit_path).has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_reloading(bool reloading) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = kSystemdPath;
        hdr.interface = kSystemdManagerIface;
        hdr.member = "Reloading";
        dbus::Writer body;
        REQUIRE(body.boolean(reloading).has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void emit_mount_properties_changed(std::string_view unit_path) const {
        dbus::Header hdr{};
        hdr.type = dbus::MessageType::signal;
        hdr.path = unit_path;
        hdr.interface = kPropertiesIface;
        hdr.member = "PropertiesChanged";
        dbus::Writer body;
        REQUIRE(body.string(kSystemdMountIface).has_value());
        REQUIRE(body.open_array("{sv}").has_value());
        REQUIRE(body.close().has_value());
        REQUIRE(body.open_array("s").has_value());
        REQUIRE(body.close().has_value());
        REQUIRE(conn->send(hdr, body).has_value());
        bus->sync();
    }

    void on_call(dbus::ReceivedMessage msg) {
        const dbus::Header& h = msg.header();
        if ((h.flags & dbus::kNoAutoStart) == 0U) {
            all_calls_no_auto_start = false;
        }
        if (hang_calls) {
            return;  // intentionally unanswered
        }
        if (h.path == kSystemdPath && h.interface == kSystemdManagerIface &&
            h.member == "Subscribe") {
            ++subscribe_calls;
            if (!subscribe_error_name.empty()) {
                reply_error(msg, subscribe_error_name, "Subscribe denied");
                return;
            }
            if (already_subscribed) {
                reply_error(msg, "org.freedesktop.systemd1.AlreadySubscribed",
                            "Client is already subscribed.");
                return;
            }
            reply_empty(msg);
            return;
        }
        if (h.path == kSystemdPath && h.interface == kSystemdManagerIface &&
            h.member == "ListUnitsByPatterns") {
            ++list_calls;
            dbus::Writer body;
            REQUIRE(body.open_array("(ssssssouso)").has_value());
            for (const FakeSystemdUnit& unit : units) {
                write_systemd_unit_tuple(body, unit.name, unit.path);
            }
            REQUIRE(body.close().has_value());
            reply_ok(msg, body);
            return;
        }
        if (h.interface == kPropertiesIface && h.member == "GetAll") {
            if (hang_get_all) {
                return;  // intentionally unanswered
            }
            if (emit_signal_and_corrupt_get_all) {
                emit_signal_and_corrupt_get_all = false;
                emit_unit_signal("UnitNew", "mnt-nas.mount", h.path);
                const std::uint32_t serial = h.serial;
                const std::string destination{h.sender};
                loop.remove(corrupt_timer);
                corrupt_timer = loop.add_timer(35ms, 0ms, [this, serial, destination] {
                    corrupt_timer = 0;
                    dbus::Header hdr{};
                    hdr.type = dbus::MessageType::method_return;
                    hdr.reply_serial = serial;
                    hdr.destination = destination;
                    dbus::Writer bad_body;
                    REQUIRE(bad_body.string("corrupt-getall").has_value());
                    REQUIRE(conn->send(hdr, bad_body).has_value());
                    bus->sync();
                });
                return;
            }
            dbus::Reader r = msg.reader();
            const auto iface = r.string();
            REQUIRE(iface.has_value());
            REQUIRE(r.finish().has_value());
            if (*iface != kSystemdMountIface) {
                reply_error(msg, "org.freedesktop.DBus.Error.UnknownInterface", "unknown iface");
                return;
            }
            if (!unknown_object_path.empty() && h.path == unknown_object_path) {
                reply_error(msg, "org.freedesktop.DBus.Error.UnknownObject", "unit gone");
                return;
            }
            for (const FakeSystemdUnit& unit : units) {
                if (unit.path == h.path) {
                    dbus::Writer body;
                    REQUIRE(body.open_array("{sv}").has_value());
                    write_prop_string(body, "Where", unit.where);
                    write_prop_string(body, "What", unit.what);
                    write_prop_string(body, "Type", unit.type);
                    write_prop_string(body, "Options", unit.options);
                    REQUIRE(body.close().has_value());
                    reply_ok(msg, body);
                    return;
                }
            }
            reply_error(msg, "org.freedesktop.DBus.Error.UnknownObject", "unit gone");
            return;
        }
        if (h.interface == kPropertiesIface && h.member == "Get") {
            dbus::Reader r = msg.reader();
            const auto iface = r.string();
            const auto prop = r.string();
            REQUIRE(iface.has_value());
            REQUIRE(prop.has_value());
            REQUIRE(r.finish().has_value());
            if (*iface != kSystemdUnitIface || *prop != "FragmentPath") {
                reply_error(msg, "org.freedesktop.DBus.Error.UnknownProperty", "unknown prop");
                return;
            }
            for (const FakeSystemdUnit& unit : units) {
                if (unit.path == h.path) {
                    dbus::Writer body;
                    REQUIRE(body.open_variant("s").has_value());
                    REQUIRE(body.string(unit.fragment_path).has_value());
                    REQUIRE(body.close().has_value());
                    reply_ok(msg, body);
                    return;
                }
            }
            reply_error(msg, "org.freedesktop.DBus.Error.UnknownObject", "unit gone");
            return;
        }
        reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod", "unexpected call");
    }
};

}  // namespace

TEST_CASE("dbus clients: systemd mount parsers handle valid, malformed, limits, and filtering") {
    // 1. ListUnitsByPatterns: keeps all `.mount` units (standalone and paired), skips others.
    {
        dbus::Writer w;
        REQUIRE(w.open_array("(ssssssouso)").has_value());
        write_systemd_unit_tuple(w, "mnt-nas.mount", "/org/freedesktop/systemd1/unit/nas_mount");
        write_systemd_unit_tuple(w, "mnt-nas.automount",
                                 "/org/freedesktop/systemd1/unit/nas_automount");
        write_systemd_unit_tuple(w, "mnt-solo.mount", "/org/freedesktop/systemd1/unit/solo_mount");
        write_systemd_unit_tuple(w, ".mount", "/org/freedesktop/systemd1/unit/empty_name");
        write_systemd_unit_tuple(w, "sshd.service", "/org/freedesktop/systemd1/unit/sshd");
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());

        const auto units = nordend::platform::parse_systemd_units(*view);
        REQUIRE(units.has_value());
        REQUIRE(units->size() == 2);
        CHECK((*units)[0] == SystemdUnitEntry{.name = "mnt-nas.mount",
                                              .path = "/org/freedesktop/systemd1/unit/nas_mount"});
        CHECK((*units)[1] == SystemdUnitEntry{.name = "mnt-solo.mount",
                                              .path = "/org/freedesktop/systemd1/unit/solo_mount"});
    }

    // Wrong signature rejected.
    {
        dbus::Writer w;
        REQUIRE(w.open_array("s").has_value());
        REQUIRE(w.string("mnt-nas.mount").has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_units(*view).has_value());
    }

    // Limit enforcement: exactly kMaxSystemdUnits passes, kMaxSystemdUnits + 1 fails.
    {
        dbus::Writer w;
        REQUIRE(w.open_array("(ssssssouso)").has_value());
        for (std::size_t i = 0; i < nordend::platform::kMaxSystemdUnits; ++i) {
            write_systemd_unit_tuple(w, "a.service", "/u");
        }
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto units = nordend::platform::parse_systemd_units(*view);
        REQUIRE(units.has_value());
        CHECK(units->empty());
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_array("(ssssssouso)").has_value());
        for (std::size_t i = 0; i <= nordend::platform::kMaxSystemdUnits; ++i) {
            write_systemd_unit_tuple(w, "a.service", "/u");
        }
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_units(*view).has_value());
    }

    // 2. Mount Properties.GetAll: valid, wrong-typed variants skipped, unknown keys skipped.
    {
        dbus::Writer w;
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "Where", "/mnt/nas/");
        write_prop_string(w, "What", "//nas/photos");
        write_prop_string(w, "Type", "cifs");
        write_prop_u32(w, "Options", 42);  // wrong variant type: skipped
        write_prop_bool(w, "ExtraFlag", true);
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());

        const auto props = nordend::platform::parse_systemd_mount_properties(*view);
        REQUIRE(props.has_value());
        CHECK(props->where == "/mnt/nas/");
        CHECK(props->what == "//nas/photos");
        CHECK(props->type == "cifs");
        CHECK(props->options.empty());

        nordend::fs::FstabMount mount;
        REQUIRE(nordend::platform::systemd_mount_from(*props, mount));
        CHECK(mount.point == "/mnt/nas");
        CHECK(mount.source == "//nas/photos");
        CHECK(mount.type == "cifs");
    }

    // Field length caps in GetAll: exact bounds pass, +1 byte rejected.
    {
        const std::string max_where =
            "/" + std::string(nordend::platform::kMaxSystemdPathBytes - 1, 'a');
        const std::string max_what(nordend::platform::kMaxSystemdWhatBytes, 'w');
        const std::string max_type(nordend::platform::kMaxSystemdTypeBytes, 't');
        dbus::Writer w;
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, "Where", max_where);
        write_prop_string(w, "What", max_what);
        write_prop_string(w, "Type", max_type);
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK(nordend::platform::parse_systemd_mount_properties(*view).has_value());
    }
    for (const auto& [key, bad_val] :
         {std::pair{std::string_view{"Where"},
                    "/" + std::string(nordend::platform::kMaxSystemdPathBytes, 'a')},
          std::pair{std::string_view{"What"},
                    std::string(nordend::platform::kMaxSystemdWhatBytes + 1, 'w')},
          std::pair{std::string_view{"Type"},
                    std::string(nordend::platform::kMaxSystemdTypeBytes + 1, 't')}}) {
        CAPTURE(key);
        dbus::Writer w;
        REQUIRE(w.open_array("{sv}").has_value());
        write_prop_string(w, key, bad_val);
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_mount_properties(*view).has_value());
    }

    // Wrong signature for GetAll rejected.
    {
        dbus::Writer w;
        REQUIRE(w.string("not-a-dict").has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_mount_properties(*view).has_value());
    }

    // 3. Filtering in systemd_mount_from(): relative Where, root Where, non-network Type.
    {
        nordend::fs::FstabMount out;
        CHECK_FALSE(nordend::platform::systemd_mount_from(
            {.where = "mnt/nas", .what = "//nas/x", .type = "cifs", .options = {}}, out));
        CHECK_FALSE(nordend::platform::systemd_mount_from(
            {.where = "/", .what = "//nas/x", .type = "cifs", .options = {}}, out));
        CHECK_FALSE(nordend::platform::systemd_mount_from(
            {.where = "", .what = "//nas/x", .type = "cifs", .options = {}}, out));
        CHECK_FALSE(nordend::platform::systemd_mount_from(
            {.where = "/mnt/data", .what = "/dev/nvme0n1p1", .type = "ext4", .options = {}}, out));
        CHECK_FALSE(nordend::platform::systemd_mount_from(
            {.where = "/tmp", .what = "tmpfs", .type = "tmpfs", .options = {}}, out));
        REQUIRE(nordend::platform::systemd_mount_from(
            {.where = "/mnt/rclone/", .what = "", .type = "fuse.rclone", .options = {}}, out));
        CHECK(out.point == "/mnt/rclone");
        CHECK(out.source == "fuse.rclone");
    }

    // 4. FragmentPath parser: absolute path, empty transient, relative path, wrong variant type.
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("s").has_value());
        REQUIRE(w.string("/etc/systemd/system/mnt-nas.mount").has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto path = nordend::platform::parse_systemd_fragment_path(*view);
        REQUIRE(path.has_value());
        CHECK(*path == "/etc/systemd/system/mnt-nas.mount");
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("s").has_value());
        REQUIRE(w.string("").has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        const auto path = nordend::platform::parse_systemd_fragment_path(*view);
        REQUIRE(path.has_value());
        CHECK(path->empty());
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("s").has_value());
        REQUIRE(w.string("relative.mount").has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_fragment_path(*view).has_value());
    }
    {
        dbus::Writer w;
        REQUIRE(w.open_variant("u").has_value());
        REQUIRE(w.uint32(7).has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_fragment_path(*view).has_value());
    }
    {
        const std::string max_frag =
            "/etc/systemd/" + std::string(nordend::platform::kMaxSystemdPathBytes - 13, 'x');
        dbus::Writer w;
        REQUIRE(w.open_variant("s").has_value());
        REQUIRE(w.string(max_frag).has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK(nordend::platform::parse_systemd_fragment_path(*view).has_value());
    }
    {
        const std::string too_long =
            "/etc/systemd/" + std::string(nordend::platform::kMaxSystemdPathBytes, 'x');
        dbus::Writer w;
        REQUIRE(w.open_variant("s").has_value());
        REQUIRE(w.string(too_long).has_value());
        REQUIRE(w.close().has_value());
        const dbus::Message msg = build_reply_message(w);
        const auto view = dbus::parse_message(msg.bytes);
        REQUIRE(view.has_value());
        CHECK_FALSE(nordend::platform::parse_systemd_fragment_path(*view).has_value());
    }

    // 5. is_systemd_unit_fragment(): standard systemd unit roots, suffix, no `..`, bounded length.
    CHECK(nordend::platform::is_systemd_unit_fragment("/etc/systemd/system/mnt-nas.mount"));
    CHECK(nordend::platform::is_systemd_unit_fragment("/run/systemd/generator/mnt-nas.automount"));
    CHECK(nordend::platform::is_systemd_unit_fragment("/usr/lib/systemd/system/a.mount"));
    CHECK(nordend::platform::is_systemd_unit_fragment("/lib/systemd/system/a.mount"));
    CHECK(nordend::platform::is_systemd_unit_fragment("/usr/local/lib/systemd/system/a.mount"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment("/mnt/nas/a.mount"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment("/tmp/a.mount"));
    CHECK_FALSE(
        nordend::platform::is_systemd_unit_fragment("/etc/systemd/system/../../mnt/nas/a.mount"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment("/etc/systemd/system/a.service"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment("/etc/systemd/.mount"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment("etc/systemd/system/a.mount"));
    CHECK_FALSE(nordend::platform::is_systemd_unit_fragment(
        "/etc/systemd/system/" + std::string(nordend::platform::kMaxSystemdPathBytes, 'a') +
        ".mount"));
}

TEST_CASE(
    "dbus clients: SystemdMounts on private dbus-daemon (read, AlreadySubscribed, signals, absent, "
    "timeout, fd leaks)") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        const std::filesystem::path socket = dir.path / "bus";
        PrivateBus daemon{socket};
        if (!daemon.running()) {
            MESSAGE("no dbus-daemon: skipped");
            return;
        }
        const auto address = dbus::parse_address("unix:path=" + socket.string());
        REQUIRE(address.has_value());

        // 1. Missing org.freedesktop.systemd1: empty list and unavailable immediately without
        // waiting for the 2 s read deadline.
        {
            EventLoop loop;
            int changes = 0;
            const auto start = std::chrono::steady_clock::now();
            const SystemdMounts client{
                loop, [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; }, *address,
                2000ms, 30ms};
            REQUIRE(run_loop_until(
                loop, [&] { return !client.available() && !client.busy(); }, 1000ms));
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(elapsed < 1000ms);
            CHECK(changes == 0);
            CHECK(client.mounts().empty());
        }

        // 2. Unreachable bus socket: unavailable immediately, empty list.
        {
            EventLoop loop;
            const dbus::Address missing{
                .kind = dbus::AddressKind::unix_path,
                .target = (dir.path / "no-such-bus").string(),
                .guid = {},
            };
            const SystemdMounts client{loop, {}, missing};
            CHECK_FALSE(client.available());
            CHECK_FALSE(client.busy());
            CHECK(client.mounts().empty());
        }

        // 3. Initial read, filtering, standalone .mount + paired .automount, signals,
        // FragmentPath retention on unit unload (restricted to standard systemd unit dirs), and
        // removal when the unit file disappears.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            const std::string nas_unit = "/etc/systemd/system/mnt-nas.mount";
            const std::string backup_unit = "/etc/systemd/system/mnt-backup.mount";
            const std::string untrusted_unit = "/mnt/dead-share/untrusted.mount";
            const std::string traversal_unit = "/etc/systemd/system/../../mnt/dead/evil.mount";
            std::set<std::string> present_fragments{nas_unit, backup_unit, untrusted_unit,
                                                    traversal_unit};
            int untrusted_checks = 0;
            const SystemdMounts::FragmentExists exists_fn = [&](const std::string& path) {
                if (path == untrusted_unit || path == traversal_unit) {
                    ++untrusted_checks;
                }
                return present_fragments.contains(path);
            };
            service.units = {
                {.name = "mnt-nas.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount",
                 .where = "/mnt/nas/",
                 .what = "//nas/photos",
                 .type = "cifs",
                 .options = "nofail",
                 .fragment_path = nas_unit},
                {.name = "mnt-nas.automount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2eautomount",
                 .where = "/mnt/nas",
                 .what = "",
                 .type = "",
                 .options = "",
                 .fragment_path = ""},
                {.name = "mnt-backup.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dbackup_2emount",
                 .where = "/mnt/backup",
                 .what = "nas:/backup",
                 .type = "nfs4",
                 .options = "defaults",
                 .fragment_path = backup_unit},
                {.name = "mnt-untrusted.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2duntrusted_2emount",
                 .where = "/mnt/untrusted",
                 .what = "//nas/untrusted",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = untrusted_unit},
                {.name = "mnt-traversal.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dtraversal_2emount",
                 .where = "/mnt/traversal",
                 .what = "//nas/traversal",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = traversal_unit},
                {.name = "mnt-local.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dlocal_2emount",
                 .where = "/mnt/local",
                 .what = "/dev/sda1",
                 .type = "ext4",
                 .options = "rw",
                 .fragment_path = ""},
                {.name = "bad-rel.mount",
                 .path = "/org/freedesktop/systemd1/unit/bad_2drel_2emount",
                 .where = "relative/share",
                 .what = "//nas/bad",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };

            int changes = 0;
            SystemdMounts client{
                loop,     [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                *address, 2000ms,
                30ms,     exists_fn};
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client.busy(); }));
            CHECK(service.all_calls_no_auto_start);
            CHECK(service.subscribe_calls == 1);
            CHECK(service.list_calls == 1);
            REQUIRE(client.mounts().size() == 4);
            CHECK(client.mounts()[0] == nordend::fs::FstabMount{.source = "nas:/backup",
                                                                .point = "/mnt/backup",
                                                                .type = "nfs4"});
            CHECK(client.mounts()[1] == nordend::fs::FstabMount{.source = "//nas/photos",
                                                                .point = "/mnt/nas",
                                                                .type = "cifs"});

            // Non-mount UnitNew and Reloading(true) do not trigger a refresh.
            const int reads_before_noise = service.list_calls;
            service.emit_unit_signal("UnitNew", "cron.service",
                                     "/org/freedesktop/systemd1/unit/cron");
            service.emit_reloading(true);
            const auto noise_wait = loop.add_timer(80ms, 0ms, [&] { loop.quit(); });
            loop.run();
            loop.remove(noise_wait);
            CHECK(service.list_calls == reads_before_noise);

            // UnitNew for a `.mount` triggers a refresh after settle.
            service.units.push_back({.name = "mnt-media.mount",
                                     .path = "/org/freedesktop/systemd1/unit/mnt_2dmedia_2emount",
                                     .where = "/mnt/media",
                                     .what = "remote:media",
                                     .type = "fuse.rclone",
                                     .options = "",
                                     .fragment_path = ""});
            service.emit_unit_signal("UnitNew", "mnt-media.mount",
                                     "/org/freedesktop/systemd1/unit/mnt_2dmedia_2emount");
            REQUIRE(run_loop_until(loop, [&] { return changes >= 2 && !client.busy(); }));
            CHECK(service.subscribe_calls == 1);  // subscribed already
            REQUIRE(client.mounts().size() == 5);

            // Unloaded unit under /etc/systemd/ is retained while its fragment exists; unloaded
            // units with non-systemd or `..` FragmentPath are dropped without probing the path.
            const int reads_before_unload = service.list_calls;
            std::erase_if(service.units, [](const FakeSystemdUnit& u) {
                return u.name == "mnt-nas.mount" || u.name == "mnt-untrusted.mount" ||
                       u.name == "mnt-traversal.mount";
            });
            service.emit_unit_signal("UnitRemoved", "mnt-nas.mount",
                                     "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount");
            REQUIRE(run_loop_until(
                loop, [&] { return service.list_calls > reads_before_unload && !client.busy(); }));
            CHECK(untrusted_checks == 0);
            REQUIRE(client.mounts().size() == 3);  // backup, media, retained nas

            // Removing the unit file and Reloading(false) drops the retained entry.
            present_fragments.erase(nas_unit);
            service.emit_reloading(false);
            REQUIRE(run_loop_until(loop, [&] { return changes >= 4 && !client.busy(); }));
            REQUIRE(client.mounts().size() == 2);

            // PropertiesChanged on Mount re-reads updated source.
            for (FakeSystemdUnit& unit : service.units) {
                if (unit.name == "mnt-backup.mount") {
                    unit.what = "nas:/backup-v2";
                    service.emit_mount_properties_changed(unit.path);
                    break;
                }
            }
            REQUIRE(run_loop_until(loop, [&] { return changes >= 5 && !client.busy(); }));
            CHECK(client.mounts()[0].source == "nas:/backup-v2");
        }

        // 4. AlreadySubscribed error from Subscribe is accepted as success.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.already_subscribed = true;
            service.units = {
                {.name = "mnt-nas.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount",
                 .where = "/mnt/nas",
                 .what = "//nas/docs",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            int changes = 0;
            SystemdMounts client{loop,
                                 [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                                 *address, 2000ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client.busy(); }));
            REQUIRE(client.mounts().size() == 1);
            CHECK(client.mounts()[0].source == "//nas/docs");
        }

        // 5. Subscribe denied (AccessDenied) still reads the initial ListUnitsByPatterns snapshot.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.subscribe_error_name = "org.freedesktop.DBus.Error.AccessDenied";
            service.units = {
                {.name = "mnt-nas.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount",
                 .where = "/mnt/nas",
                 .what = "//nas/readonly",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            int changes = 0;
            SystemdMounts client{loop,
                                 [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                                 *address, 2000ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client.busy(); }));
            CHECK(service.subscribe_calls == 1);
            CHECK(service.list_calls == 1);
            REQUIRE(client.mounts().size() == 1);
            CHECK(client.mounts()[0].source == "//nas/readonly");
        }

        // 6. UnknownObject from Properties.GetAll on one unit skips it without aborting the rest.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.unknown_object_path = "/org/freedesktop/systemd1/unit/mnt_2dgone_2emount";
            service.units = {
                {.name = "mnt-gone.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dgone_2emount",
                 .where = "/mnt/gone",
                 .what = "//nas/gone",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
                {.name = "mnt-ok.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dok_2emount",
                 .where = "/mnt/ok",
                 .what = "//nas/ok",
                 .type = "nfs4",
                 .options = "",
                 .fragment_path = ""},
            };
            int changes = 0;
            SystemdMounts client{loop,
                                 [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                                 *address, 2000ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client.busy(); }));
            REQUIRE(client.mounts().size() == 1);
            CHECK(client.mounts()[0].point == "/mnt/ok");
            CHECK(client.mounts()[0].source == "//nas/ok");
        }

        // 7. Signal arriving while a round fails with a malformed GetAll reply is not dropped.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.emit_signal_and_corrupt_get_all = true;
            service.units = {
                {.name = "mnt-nas.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount",
                 .where = "/mnt/nas",
                 .what = "//nas/recovered",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            int changes = 0;
            SystemdMounts client{loop,
                                 [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                                 *address, 2000ms, 10ms};
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client.busy(); }));
            CHECK(service.list_calls >= 2);
            REQUIRE(client.mounts().size() == 1);
            CHECK(client.mounts()[0].source == "//nas/recovered");
        }

        // 8. Self-destruction inside the changed callback is safe.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.units = {
                {.name = "mnt-nas.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount",
                 .where = "/mnt/nas",
                 .what = "//nas/docs",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            std::unique_ptr<SystemdMounts> self_destroying;
            bool destroyed = false;
            std::string tag_after;
            self_destroying = std::make_unique<SystemdMounts>(
                loop,
                [&, tag = std::string{"alive"}](const std::vector<nordend::fs::FstabMount>&) {
                    self_destroying.reset();
                    tag_after = tag;
                    destroyed = true;
                },
                *address, 2000ms, 30ms);
            REQUIRE(run_loop_until(loop, [&] { return destroyed; }));
            CHECK(self_destroying == nullptr);
            CHECK(tag_after == "alive");
        }

        // 9. Hanging Subscribe and hanging Properties.GetAll both stop at the shared read deadline.
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.hang_calls = true;
            int changes = 0;
            const auto start = std::chrono::steady_clock::now();
            const SystemdMounts client{
                loop, [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; }, *address,
                150ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return !client.busy(); }, 1500ms));
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(elapsed >= 100ms);
            CHECK(elapsed < 1000ms);
            CHECK(changes == 0);
            CHECK(client.mounts().empty());
        }
        {
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.hang_get_all = true;
            service.units = {
                {.name = "mnt-hang.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2dhang_2emount",
                 .where = "/mnt/hang",
                 .what = "//nas/hang",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            int changes = 0;
            const auto start = std::chrono::steady_clock::now();
            const SystemdMounts client{
                loop, [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; }, *address,
                150ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return !client.busy(); }, 1500ms));
            const auto elapsed = std::chrono::steady_clock::now() - start;
            CHECK(service.list_calls == 1);
            CHECK(elapsed >= 100ms);
            CHECK(elapsed < 1000ms);
            CHECK(changes == 0);
            CHECK(client.mounts().empty());
        }

        // 10. End-to-end: SystemdMounts -> fs::set_systemd_mounts() -> fs::missing_mount().
        {
            struct SystemdMountsGuard {
                SystemdMountsGuard() = default;

                ~SystemdMountsGuard() { nordend::fs::set_systemd_mounts({}); }

                SystemdMountsGuard(const SystemdMountsGuard&) = delete;
                SystemdMountsGuard& operator=(const SystemdMountsGuard&) = delete;
                SystemdMountsGuard(SystemdMountsGuard&&) = delete;
                SystemdMountsGuard& operator=(SystemdMountsGuard&&) = delete;
            };

            const SystemdMountsGuard reset_systemd;

            const std::filesystem::path share = dir.path / "e2e-share";
            std::filesystem::create_directories(share / "sub");
            EventLoop loop;
            FakeSystemdService service{loop, *address};
            service.units = {
                {.name = "mnt-e2e.mount",
                 .path = "/org/freedesktop/systemd1/unit/mnt_2de2e_2emount",
                 .where = share.string(),
                 .what = "//nas/e2e",
                 .type = "cifs",
                 .options = "",
                 .fragment_path = ""},
            };
            bool published = false;
            SystemdMounts client{loop,
                                 [&](const std::vector<nordend::fs::FstabMount>& mounts) {
                                     nordend::fs::set_systemd_mounts(mounts);
                                     published = true;
                                 },
                                 *address, 2000ms, 30ms};
            REQUIRE(run_loop_until(loop, [&] { return published && !client.busy(); }));
            const std::optional<nordend::fs::FstabMount> missing =
                nordend::fs::missing_mount({}, share / "sub");
            REQUIRE(missing.has_value());
            CHECK(missing.value_or(nordend::fs::FstabMount{}).source == "//nas/e2e");
            CHECK(missing.value_or(nordend::fs::FstabMount{}).point == share);
        }
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}

namespace {

dbus::Address unix_address(const std::filesystem::path& socket) {
    const auto address = dbus::parse_address("unix:path=" + socket.string());
    REQUIRE(address.has_value());
    return *address;
}

void spin_loop(EventLoop& loop, std::chrono::milliseconds duration) {
    const auto stop = loop.add_timer(duration, 0ms, [&] { loop.quit(); });
    loop.run();
    loop.remove(stop);
}

std::unique_ptr<PrivateBus> start_fresh_bus(std::unique_ptr<PrivateBus>& old,
                                            const std::filesystem::path& socket) {
    if (old) {
        old->kill();
        old.reset();
    }
    std::error_code ignored;
    std::filesystem::remove(socket, ignored);
    auto bus = std::make_unique<PrivateBus>(socket);
    REQUIRE(bus->running());
    return bus;
}

bool has_private_dbus(const std::filesystem::path& dir) {
    const std::filesystem::path probe = dir / "probe";
    PrivateBus daemon{probe};
    const bool ok = daemon.running();
    daemon.kill();
    std::error_code ignored;
    std::filesystem::remove(probe, ignored);
    if (!ok) {
        MESSAGE("no dbus-daemon: skipped");
    }
    return ok;
}

FakeSystemdUnit make_systemd_unit(std::string name, std::string where, std::string what,
                                  std::string type = "cifs") {
    std::string safe = name;
    std::ranges::replace(safe, '-', '_');
    std::ranges::replace(safe, '.', '_');
    return {.name = std::move(name),
            .path = "/org/freedesktop/systemd1/unit/" + safe,
            .where = std::move(where),
            .what = std::move(what),
            .type = std::move(type),
            .options = {},
            .fragment_path = {}};
}

// Listening AF_UNIX socket that immediately closes every accepted client and records timestamps.
// Used to observe reconnect backoff intervals without sleeping blindly.
struct RejectingSocket {
    EventLoop& loop;
    std::filesystem::path socket_path;
    dbus::UniqueFd listen_fd;
    EventLoop::SourceId source{0};
    std::vector<std::chrono::steady_clock::time_point> attempts;

    RejectingSocket(EventLoop& event_loop, std::filesystem::path path)
        : loop{event_loop}, socket_path{std::move(path)} {
        std::error_code ignored;
        std::filesystem::remove(socket_path, ignored);

        const int type = static_cast<int>(static_cast<unsigned>(SOCK_STREAM) |
                                          static_cast<unsigned>(SOCK_CLOEXEC) |
                                          static_cast<unsigned>(SOCK_NONBLOCK));
        listen_fd = dbus::UniqueFd{::socket(AF_UNIX, type, 0)};
        REQUIRE(listen_fd.valid());

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const std::string text = socket_path.string();
        REQUIRE(text.size() < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, text.data(), text.size());
        const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + text.size() + 1U);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX bind() takes sockaddr*
        REQUIRE(::bind(listen_fd.get(), reinterpret_cast<const sockaddr*>(&addr), len) == 0);
        REQUIRE(::listen(listen_fd.get(), 16) == 0);

        source = loop.add_fd(listen_fd.get(), POLLIN, [this](short /*revents*/) {
            while (true) {
                const int fd = ::accept(listen_fd.get(), nullptr, nullptr);
                if (fd < 0) {
                    break;
                }
                attempts.push_back(std::chrono::steady_clock::now());
                ::close(fd);
            }
        });
    }

    ~RejectingSocket() {
        loop.remove(source);
        listen_fd.reset();
        std::error_code ignored;
        std::filesystem::remove(socket_path, ignored);
    }

    RejectingSocket(const RejectingSocket&) = delete;
    RejectingSocket& operator=(const RejectingSocket&) = delete;
    RejectingSocket(RejectingSocket&&) = delete;
    RejectingSocket& operator=(RejectingSocket&&) = delete;
};

}  // namespace

TEST_CASE("dbus clients: ReconnectBackoff grows exponentially, caps, and resets after stability") {
    using nordend::platform::ReconnectBackoff;

    CHECK(Udisks::kDefaultReconnectInitial == 1s);
    CHECK(Udisks::kDefaultReconnectMax == 30s);
    CHECK(SystemdMounts::kDefaultReconnectInitial == 1s);
    CHECK(SystemdMounts::kDefaultReconnectMax == 30s);

    const auto t0 = ReconnectBackoff::Clock::now();
    ReconnectBackoff backoff{"test", 1s, 30s};
    backoff.note_ready(t0);

    CHECK(backoff.next_delay(t0 + 10ms) == 1s);
    CHECK(backoff.next_delay(t0 + 1010ms) == 2s);
    CHECK(backoff.next_delay(t0 + 3010ms) == 4s);
    CHECK(backoff.next_delay(t0 + 7010ms) == 8s);
    CHECK(backoff.next_delay(t0 + 15010ms) == 16s);
    CHECK(backoff.next_delay(t0 + 31010ms) == 30s);
    CHECK(backoff.next_delay(t0 + 61010ms) == 30s);

    // Short-lived (< 30 s) does not reset; >= 30 s resets back to 1 s.
    const auto t1 = t0 + 100s;
    backoff.note_ready(t1);
    CHECK(backoff.next_delay(t1 + 29999ms) == 30s);
    const auto t2 = t1 + 40s;
    backoff.note_ready(t2);
    CHECK(backoff.next_delay(t2 + 30s) == 1s);
    CHECK(backoff.next_delay(t2 + 31s) == 2s);

    // Odd cap doubles without skipping; non-positive initial clamps to 1 ms.
    ReconnectBackoff odd{"odd", 1ms, 3ms};
    CHECK(odd.next_delay(t0) == 1ms);
    CHECK(odd.next_delay(t0) == 2ms);
    CHECK(odd.next_delay(t0) == 3ms);
    CHECK(odd.next_delay(t0) == 3ms);
    ReconnectBackoff clamped{"clamped", 0ms, 0ms};
    CHECK(clamped.next_delay(t0) == 1ms);
}

TEST_CASE("dbus clients: Udisks reconnect, NameOwnerChanged, backoff, and pending calls") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        if (!has_private_dbus(dir.path)) {
            return;
        }

        // 1. No bus at start: never retries when a bus later appears at that socket.
        {
            const std::filesystem::path socket = dir.path / "no-start-bus";
            const dbus::Address address = unix_address(socket);
            EventLoop loop;
            int changes = 0;
            const Udisks udisks{loop, [&] { ++changes; }, address, 10ms, 40ms};
            CHECK_FALSE(udisks.available());

            PrivateBus late_daemon{socket};
            REQUIRE(late_daemon.running());
            FakeUdisksService late_service{loop, address};
            spin_loop(loop, 60ms);
            CHECK_FALSE(udisks.available());
            CHECK(udisks.volumes().empty());
            CHECK(changes == 0);
            CHECK(late_service.managed_reads == 0);
        }

        // 2. Live-bus udisks2 restart (NameOwnerChanged) + bus kill/restart with pending
        // mount/unmount/loop-probe calls failing exactly once, then recovery.
        {
            const std::filesystem::path socket = dir.path / "restart-bus";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            auto service = std::make_unique<FakeUdisksService>(loop, address);
            int changes = 0;
            Udisks udisks{loop, [&] { ++changes; }, address, 25ms, 200ms};
            REQUIRE(run_loop_until(loop, [&] { return udisks.volumes().size() == 1; }));

            // Service disappears -> volumes clear and changed() fires.
            const int before_drop = changes;
            service.reset();
            REQUIRE(run_loop_until(loop, [&] { return udisks.volumes().empty(); }));
            CHECK(changes > before_drop);

            // Service returns -> NameOwnerChanged triggers full GetManagedObjects.
            const int before_return = changes;
            service = std::make_unique<FakeUdisksService>(loop, address);
            service->include_second_usb = true;
            service->delay_mount_reply = true;
            service->delay_unmount_reply = true;
            service->hold_loop_probe = true;
            REQUIRE(run_loop_until(loop, [&] { return udisks.volumes().size() == 2; }));
            CHECK(changes > before_return);

            // Start pending mount, unmount, and loop-probe calls, then kill the bus.
            const std::filesystem::path iso = dir.path / "probe.iso";
            std::ofstream{iso, std::ios::binary} << "ISO-PROBE";
            int mount_cb = 0;
            int unmount_cb = 0;
            int image_cb = 0;
            std::string mount_err;
            std::string unmount_err;
            std::string image_err;
            udisks.mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                         [&](const std::filesystem::path&, const std::string& e) {
                             ++mount_cb;
                             mount_err = e;
                         });
            udisks.unmount("/org/freedesktop/UDisks2/block_devices/sdb1",
                           [&](const std::string& e) {
                               ++unmount_cb;
                               unmount_err = e;
                           });
            udisks.mount_image(iso, [&](const std::filesystem::path&, const std::string& e) {
                ++image_cb;
                image_err = e;
            });
            REQUIRE(run_loop_until(loop, [&] {
                return service->mount_calls >= 1 && service->unmount_calls >= 1 &&
                       service->loop_mount_attempts >= 1;
            }));

            const int before_loss = changes;
            daemon->kill();
            service.reset();
            REQUIRE(run_loop_until(loop, [&] {
                return !udisks.available() && udisks.volumes().empty() && mount_cb == 1 &&
                       unmount_cb == 1 && image_cb == 1;
            }));
            CHECK(changes > before_loss);
            CHECK_FALSE(mount_err.empty());
            CHECK_FALSE(unmount_err.empty());
            CHECK_FALSE(image_err.empty());

            // Fresh bus on the same socket -> list and calls recover, old callbacks stay 1.
            daemon = start_fresh_bus(daemon, socket);
            service = std::make_unique<FakeUdisksService>(loop, address);
            service->include_second_usb = true;
            REQUIRE(run_loop_until(
                loop, [&] { return udisks.available() && udisks.volumes().size() == 2; }));
            CHECK(mount_cb == 1);
            CHECK(unmount_cb == 1);
            CHECK(image_cb == 1);

            bool mount_ok = false;
            udisks.mount("/org/freedesktop/UDisks2/block_devices/sdb1",
                         [&](const std::filesystem::path& p, const std::string& e) {
                             mount_ok = e.empty() && p == "/run/media/test/USBSTICK";
                         });
            REQUIRE(run_loop_until(loop, [&] { return mount_ok; }));
        }

        // 3. Consecutive failed attempts grow the delay exponentially; destroying during backoff
        // is clean under ASan/TSan.
        {
            const std::filesystem::path socket = dir.path / "backoff-grow";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            auto service = std::make_unique<FakeUdisksService>(loop, address);
            int late_changes = 0;
            auto udisks =
                std::make_unique<Udisks>(loop, [&] { ++late_changes; }, address, 40ms, 800ms);
            REQUIRE(run_loop_until(loop, [&] { return udisks->volumes().size() == 1; }));

            daemon->kill();
            service.reset();
            REQUIRE(run_loop_until(loop, [&] { return !udisks->available(); }));

            RejectingSocket sink{loop, socket};
            REQUIRE(run_loop_until(loop, [&] { return sink.attempts.size() >= 4; }));
            const auto d1 = sink.attempts[1] - sink.attempts[0];
            const auto d2 = sink.attempts[2] - sink.attempts[1];
            const auto d3 = sink.attempts[3] - sink.attempts[2];
            CHECK(d2 > d1);
            CHECK(d3 > d2);
            CHECK(d3 >= 220ms);

            late_changes = 0;
            udisks.reset();
            spin_loop(loop, 60ms);
            CHECK(late_changes == 0);
        }

        // 4. Short-lived connections do not reset the backoff to the initial delay.
        {
            const std::filesystem::path socket = dir.path / "short-lived";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            auto service = std::make_unique<FakeUdisksService>(loop, address);
            Udisks udisks{loop, [] {}, address, 40ms, 5000ms};
            REQUIRE(run_loop_until(loop, [&] { return udisks.volumes().size() == 1; }));

            const auto restart_and_wait = [&] {
                const auto lost_at = std::chrono::steady_clock::now();
                daemon->kill();
                service.reset();
                REQUIRE(run_loop_until(loop, [&] { return !udisks.available(); }));
                daemon = start_fresh_bus(daemon, socket);
                service = std::make_unique<FakeUdisksService>(loop, address);
                REQUIRE(run_loop_until(
                    loop, [&] { return udisks.available() && udisks.volumes().size() == 1; }));
                return std::chrono::steady_clock::now() - lost_at;
            };

            // 1st drop: 40 ms, 2nd: 80 ms, 3rd: 160 ms (none survived 5000 ms).
            (void)restart_and_wait();
            (void)restart_and_wait();
            CHECK(restart_and_wait() >= 140ms);
        }
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}

TEST_CASE("dbus clients: SystemdMounts reconnects after bus restart and respects unavailable") {
    const int fds_before = count_open_fds();
    {
        const TempDir dir;
        if (!has_private_dbus(dir.path)) {
            return;
        }

        // 1. No bus at start: never retries when a bus later appears at that socket.
        {
            const std::filesystem::path socket = dir.path / "no-start-systemd";
            const dbus::Address address = unix_address(socket);
            EventLoop loop;
            int changes = 0;
            const SystemdMounts client{
                loop,    [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                address, 2000ms,
                20ms,    {},
                10ms,    40ms};
            CHECK_FALSE(client.available());

            PrivateBus late_daemon{socket};
            REQUIRE(late_daemon.running());
            FakeSystemdService late_service{loop, address};
            spin_loop(loop, 60ms);
            CHECK_FALSE(client.available());
            CHECK(client.mounts().empty());
            CHECK(changes == 0);
            CHECK(late_service.subscribe_calls == 0);
        }

        // 2. Bus present at start, but no systemd on it: hits ServiceUnknown once and never retries
        // even when systemd later registers on the same bus.
        {
            const std::filesystem::path socket = dir.path / "no-start-systemd-service";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            int changes = 0;
            const SystemdMounts client{
                loop,    [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                address, 2000ms,
                20ms,    {},
                10ms,    40ms};
            REQUIRE(run_loop_until(loop, [&] { return !client.available() && !client.busy(); }));
            CHECK(client.mounts().empty());
            CHECK(changes == 0);

            FakeSystemdService late_service{loop, address};
            late_service.units = {make_systemd_unit("mnt-nas.mount", "/mnt/nas", "//nas/photos")};
            spin_loop(loop, 80ms);
            CHECK_FALSE(client.available());
            CHECK(client.mounts().empty());
            CHECK(changes == 0);
            CHECK(late_service.subscribe_calls == 0);
        }

        // 3. Bus kill and restart: retains snapshot while disconnected, reconnects, re-subscribes,
        // refreshes mounts, notifies changed(), follows live signals, and destroys cleanly during
        // backoff.
        {
            const std::filesystem::path socket = dir.path / "restart-systemd";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            auto service = std::make_unique<FakeSystemdService>(loop, address);
            service->units = {make_systemd_unit("mnt-nas.mount", "/mnt/nas", "//nas/photos")};

            int changes = 0;
            auto client = std::make_unique<SystemdMounts>(
                loop, [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; }, address,
                2000ms, 20ms, SystemdMounts::FragmentExists{}, 25ms, 200ms);
            REQUIRE(run_loop_until(loop, [&] { return changes >= 1 && !client->busy(); }));
            REQUIRE(client->mounts().size() == 1);

            daemon->kill();
            service.reset();
            REQUIRE(run_loop_until(loop, [&] { return !client->available() && !client->busy(); }));
            CHECK(client->mounts().size() == 1);  // protection snapshot stays intact

            daemon = start_fresh_bus(daemon, socket);
            service = std::make_unique<FakeSystemdService>(loop, address);
            service->units = {
                make_systemd_unit("mnt-nas.mount", "/mnt/nas", "//nas/photos"),
                make_systemd_unit("mnt-archive.mount", "/mnt/archive", "nas:/archive", "nfs4"),
            };
            REQUIRE(run_loop_until(loop, [&] {
                return client->available() && !client->busy() && client->mounts().size() == 2;
            }));
            CHECK(service->subscribe_calls == 1);
            CHECK(service->list_calls == 1);
            CHECK(changes >= 2);

            service->units.push_back(
                make_systemd_unit("mnt-extra.mount", "/mnt/extra", "//nas/extra"));
            service->emit_unit_signal("UnitNew", "mnt-extra.mount", service->units.back().path);
            REQUIRE(run_loop_until(
                loop, [&] { return !client->busy() && client->mounts().size() == 3; }));

            // Destroying SystemdMounts while waiting in reconnect backoff is clean under ASan/TSan.
            daemon->kill();
            service.reset();
            REQUIRE(run_loop_until(loop, [&] { return !client->available(); }));
            const int before_destroy = changes;
            client.reset();
            spin_loop(loop, 60ms);
            CHECK(changes == before_destroy);
        }

        // 4. After reconnect, if systemd is not yet registered on the bus (ServiceUnknown),
        // keep retrying through ReconnectBackoff and catch systemd once it appears.
        {
            const std::filesystem::path socket = dir.path / "systemd-delayed-after-reconnect";
            const dbus::Address address = unix_address(socket);
            std::unique_ptr<PrivateBus> daemon;
            daemon = start_fresh_bus(daemon, socket);

            EventLoop loop;
            auto service = std::make_unique<FakeSystemdService>(loop, address);
            service->units = {make_systemd_unit("mnt-nas.mount", "/mnt/nas", "//nas/photos")};
            int changes = 0;
            SystemdMounts client{
                loop,    [&](const std::vector<nordend::fs::FstabMount>&) { ++changes; },
                address, 2000ms,
                20ms,    {},
                20ms,    200ms};
            REQUIRE(run_loop_until(loop, [&] {
                return changes >= 1 && !client.busy() && client.mounts().size() == 1;
            }));

            daemon->kill();
            service.reset();
            REQUIRE(run_loop_until(loop, [&] { return !client.available() && !client.busy(); }));

            // Fresh bus without systemd yet: wait via NameOwnerChanged until SystemdMounts
            // connects, hits ServiceUnknown, and closes its socket while keeping the snapshot.
            daemon = start_fresh_bus(daemon, socket);
            {
                auto watcher = dbus::Connection::connect(address);
                REQUIRE(watcher.has_value());
                std::string seen_client;
                bool client_closed = false;
                bool match_added = false;
                dbus::MatchRule rule{.sender = std::string{kBusService},
                                     .path = std::string{kBusPath},
                                     .path_namespace = {},
                                     .interface = std::string{kBusService},
                                     .member = "NameOwnerChanged",
                                     .arg0 = {},
                                     .has_arg0 = false};
                REQUIRE((*watcher)
                            ->add_match(
                                std::move(rule),
                                [&](const dbus::ReceivedMessage& msg) {
                                    if (msg.header().signature != "sss") {
                                        return;
                                    }
                                    dbus::Reader r = msg.reader();
                                    const auto name = r.string();
                                    const auto old_owner = r.string();
                                    const auto new_owner = r.string();
                                    if (!name || !old_owner || !new_owner || !r.finish() ||
                                        *name == (*watcher)->unique_name()) {
                                        return;
                                    }
                                    if (old_owner->empty() && !new_owner->empty() &&
                                        seen_client.empty()) {
                                        seen_client.assign(*new_owner);
                                    } else if (!seen_client.empty() && *old_owner == seen_client &&
                                               new_owner->empty()) {
                                        client_closed = true;
                                    }
                                },
                                [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                    REQUIRE(reply.has_value());
                                    match_added = true;
                                })
                            .has_value());
                REQUIRE(dbus::run_until(
                    **watcher, [&] { return match_added; }, dbus::Connection::Clock::now() + 5s));
                DbusLoop watcher_loop{loop, **watcher, "watcher"};
                REQUIRE(run_loop_until(
                    loop, [&] { return client_closed && !client.available() && !client.busy(); }));
            }
            CHECK(client.mounts().size() == 1);  // protection snapshot kept while waiting

            // Systemd registers late on the same bus: backoff catches it and refreshes mounts.
            service = std::make_unique<FakeSystemdService>(loop, address);
            service->units = {
                make_systemd_unit("mnt-nas.mount", "/mnt/nas", "//nas/photos"),
                make_systemd_unit("mnt-archive.mount", "/mnt/archive", "nas:/archive", "nfs4"),
            };
            REQUIRE(run_loop_until(loop, [&] {
                return client.available() && !client.busy() && client.mounts().size() == 2;
            }));
            CHECK(service->subscribe_calls == 1);
            CHECK(service->list_calls == 1);
            CHECK(changes >= 2);

            service->units.push_back(
                make_systemd_unit("mnt-extra.mount", "/mnt/extra", "//nas/extra"));
            service->emit_unit_signal("UnitNew", "mnt-extra.mount", service->units.back().path);
            REQUIRE(run_loop_until(loop,
                                   [&] { return !client.busy() && client.mounts().size() == 3; }));
        }
    }
    if (fds_before >= 0) {
        CHECK(count_open_fds() == fds_before);
    }
}
