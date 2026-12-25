#include "nordend/platform/udisks.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "reconnect_backoff.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr std::string_view kService = "org.freedesktop.UDisks2";
constexpr std::string_view kManagerPath = "/org/freedesktop/UDisks2";
constexpr std::string_view kObjectManager = "org.freedesktop.DBus.ObjectManager";
constexpr std::string_view kBlock = "org.freedesktop.UDisks2.Block";
constexpr std::string_view kFilesystem = "org.freedesktop.UDisks2.Filesystem";
constexpr std::string_view kEncrypted = "org.freedesktop.UDisks2.Encrypted";
constexpr std::string_view kDrive = "org.freedesktop.UDisks2.Drive";
constexpr std::string_view kLoop = "org.freedesktop.UDisks2.Loop";
constexpr std::string_view kManager = "org.freedesktop.UDisks2.Manager";
constexpr std::string_view kProperties = "org.freedesktop.DBus.Properties";
constexpr std::string_view kManagerObject = "/org/freedesktop/UDisks2/Manager";
// A new loop device or a volume just unlocked gets its Filesystem once udisks2 has probed it: try
// mounting that often.
constexpr std::chrono::milliseconds kProbeWait{100};
constexpr int kProbeTries = 40;
// Signals come in bursts (a disk plugged in: a dozen objects): read the objects once after.
constexpr std::chrono::milliseconds kSettle{150};
// Upper bound on objects decoded from one GetManagedObjects reply to prevent memory amplification.
constexpr std::size_t kMaxManagedObjects = 8192;

// "ay" byte strings (device names, mount points) are NUL-terminated; stop at the first NUL so
// interior NUL bytes from untrusted wire data cannot confuse C++ paths vs POSIX c_str().
std::string bytes_text(std::span<const std::byte> bytes) {
    const auto nul = std::ranges::find(bytes, std::byte{0});
    const auto len = static_cast<std::size_t>(nul - bytes.begin());
    std::string text;
    text.resize(len);
    if (len > 0) {
        std::memcpy(text.data(), bytes.data(), len);
    }
    return text;
}

std::expected<void, dbus::Error> read_block_properties(dbus::Reader& reader, UdisksObject& object) {
    if (!object.block) {
        object.block = true;
        object.drive = "/";
    }
    return dbus::read_properties(
        reader,
        [&object](std::string_view key,
                  dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (key == "Device") {
                std::span<const std::byte> raw;
                const auto matched = value.read_bytes(raw);
                if (!matched) {
                    return std::unexpected(matched.error());
                }
                if (*matched) {
                    object.device = bytes_text(raw);
                }
            } else if (key == "Size") {
                if (const auto r = value.read_uint64(object.size); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "IdUsage") {
                if (const auto r = value.read_string(object.id_usage); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "IdType") {
                if (const auto r = value.read_string(object.id_type); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "CryptoBackingDevice") {
                if (const auto r = value.read_object_path(object.crypto_backing_device); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "IdLabel") {
                if (const auto r = value.read_string(object.id_label); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "IdUUID") {
                if (const auto r = value.read_string(object.id_uuid); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "HintIgnore") {
                if (const auto r = value.read_bool(object.hint_ignore); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "HintSystem") {
                if (const auto r = value.read_bool(object.hint_system); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "Drive") {
                if (const auto r = value.read_object_path(object.drive); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "ReadOnly") {
                if (const auto r = value.read_bool(object.read_only); !r) {
                    return std::unexpected(r.error());
                }
            }
            return {};
        });
}

std::expected<void, dbus::Error> read_filesystem_properties(dbus::Reader& reader,
                                                            UdisksObject& object) {
    object.filesystem = true;
    return dbus::read_properties(
        reader,
        [&object](std::string_view key,
                  dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (key != "MountPoints") {
                return {};
            }
            const auto matched = value.read_as(
                "aay", [&object](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                    if (const auto entered = r.enter_array(); !entered) {
                        return std::unexpected(entered.error());
                    }
                    std::vector<std::filesystem::path> points;
                    while (!r.at_end()) {
                        const auto raw = r.bytes();
                        if (!raw) {
                            return std::unexpected(raw.error());
                        }
                        points.emplace_back(bytes_text(*raw));
                    }
                    if (const auto left = r.leave(); !left) {
                        return std::unexpected(left.error());
                    }
                    object.mount_points = std::move(points);
                    return {};
                });
            if (!matched) {
                return std::unexpected(matched.error());
            }
            return {};
        });
}

std::expected<void, dbus::Error> read_drive_properties(dbus::Reader& reader, UdisksObject& object) {
    object.drive_interface = true;
    return dbus::read_properties(
        reader,
        [&object](std::string_view key,
                  dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (key == "Removable") {
                if (const auto r = value.read_bool(object.removable); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "Ejectable") {
                if (const auto r = value.read_bool(object.ejectable); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "CanPowerOff") {
                if (const auto r = value.read_bool(object.can_power_off); !r) {
                    return std::unexpected(r.error());
                }
            } else if (key == "ConnectionBus") {
                if (const auto r = value.read_string(object.connection_bus); !r) {
                    return std::unexpected(r.error());
                }
            }
            return {};
        });
}

std::expected<void, dbus::Error> read_loop_properties(dbus::Reader& reader, UdisksObject& object) {
    object.loop = true;
    return dbus::read_properties(
        reader,
        [&object](std::string_view key,
                  dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (key != "BackingFile") {
                return {};
            }
            std::span<const std::byte> raw;
            const auto matched = value.read_bytes(raw);
            if (!matched) {
                return std::unexpected(matched.error());
            }
            if (*matched) {
                object.backing_file = bytes_text(raw);
            }
            return {};
        });
}

std::expected<void, dbus::Error> write_empty_options(dbus::Writer& body) {
    if (const auto ok = body.open_array("{sv}"); !ok) {
        return std::unexpected(ok.error());
    }
    return body.close();
}

std::expected<void, dbus::Error> write_bool_option(dbus::Writer& body, std::string_view key,
                                                   bool value) {
    if (const auto ok = body.open_dict_entry(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = body.string(key); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = body.open_variant("b"); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = body.boolean(value); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = body.close(); !ok) {
        return std::unexpected(ok.error());
    }
    return body.close();
}

// The device has no Filesystem yet (udisks2 still probing it), or never will.
bool no_filesystem(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name == "org.freedesktop.DBus.Error.UnknownMethod" ||
            error.name == "org.freedesktop.DBus.Error.UnknownInterface" ||
            error.name == "org.freedesktop.DBus.Error.UnknownObject");
}

bool is_service_unavailable(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name.ends_with(".ServiceUnknown") || error.name.ends_with(".NameHasNoOwner"));
}

std::string error_text(const dbus::CallError& error) {
    if (!error.message.empty()) {
        return error.message;
    }
    if (!error.name.empty()) {
        return error.name;
    }
    if (error.kind == dbus::CallErrorKind::timeout) {
        return "call timed out";
    }
    if (error.kind == dbus::CallErrorKind::disconnected) {
        return "connection lost";
    }
    return "D-Bus error";
}

// udisks2's errors as a person reads them.
std::string readable(const dbus::CallError& error) {
    if (error.kind != dbus::CallErrorKind::remote) {
        return error_text(error);
    }
    const std::string& name = error.name;
    if (name.ends_with(".DeviceBusy")) {
        return core::translatable("in use");
    }
    if (name.ends_with(".NotAuthorized") || name.ends_with(".NotAuthorizedCanObtain") ||
        name.ends_with(".NotAuthorizedDismissed")) {
        return core::tr("not allowed");
    }
    std::string message = error.message;
    // "Error mounting /dev/sdb1 at /run/media/me/x: wrong fs type..." -> after the last ": ".
    if (const std::size_t colon = message.rfind(": "); colon != std::string::npos) {
        message = message.substr(colon + 2);
    }
    return message.empty() ? name : message;
}

// libblockdev's words for a passphrase that opens no key slot (EPERM before its 3.0).
bool is_wrong_passphrase(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote && error.name.ends_with(".Error.Failed") &&
           (error.message.contains("Incorrect passphrase") ||
            error.message.contains("Operation not permitted"));
}

std::expected<std::string, dbus::Error> read_single_string(const dbus::ReceivedMessage& reply) {
    if (reply.header().signature != "s") {
        return std::unexpected(dbus::Error{"unexpected reply signature"});
    }
    dbus::Reader reader = reply.reader();
    const auto text = reader.string();
    if (!text) {
        return std::unexpected(text.error());
    }
    if (const auto done = reader.finish(); !done) {
        return std::unexpected(done.error());
    }
    return std::string{*text};
}

std::expected<std::string, dbus::Error> read_single_object_path(
    const dbus::ReceivedMessage& reply) {
    if (reply.header().signature != "o") {
        return std::unexpected(dbus::Error{"unexpected reply signature"});
    }
    dbus::Reader reader = reply.reader();
    const auto path = reader.object_path();
    if (!path) {
        return std::unexpected(path.error());
    }
    if (const auto done = reader.finish(); !done) {
        return std::unexpected(done.error());
    }
    return std::string{*path};
}

}  // namespace

std::expected<std::vector<UdisksObject>, dbus::Error> parse_managed_objects(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "a{oa{sa{sv}}}") {
        return std::unexpected(dbus::Error{"unexpected GetManagedObjects signature"});
    }
    dbus::Reader reader = message.reader(limits);
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }

    std::vector<UdisksObject> objects;
    while (!reader.at_end()) {
        if (objects.size() >= kMaxManagedObjects) {
            return std::unexpected(dbus::Error{"too many managed objects"});
        }
        if (const auto entry = reader.enter_dict_entry(); !entry) {
            return std::unexpected(entry.error());
        }
        const auto path = reader.object_path();
        if (!path) {
            return std::unexpected(path.error());
        }
        UdisksObject object;
        object.path.assign(*path);

        if (const auto ifaces = reader.enter_array(); !ifaces) {
            return std::unexpected(ifaces.error());
        }
        while (!reader.at_end()) {
            if (const auto iface_entry = reader.enter_dict_entry(); !iface_entry) {
                return std::unexpected(iface_entry.error());
            }
            const auto iface = reader.string();
            if (!iface) {
                return std::unexpected(iface.error());
            }
            std::expected<void, dbus::Error> props_ok;
            if (*iface == kBlock) {
                props_ok = read_block_properties(reader, object);
            } else if (*iface == kFilesystem) {
                props_ok = read_filesystem_properties(reader, object);
            } else if (*iface == kDrive) {
                props_ok = read_drive_properties(reader, object);
            } else if (*iface == kLoop) {
                props_ok = read_loop_properties(reader, object);
            } else {
                props_ok = reader.skip();
            }
            if (!props_ok) {
                return std::unexpected(props_ok.error());
            }
            if (const auto left = reader.leave(); !left) {
                return std::unexpected(left.error());
            }
        }
        if (const auto left = reader.leave(); !left) {
            return std::unexpected(left.error());
        }
        if (const auto left = reader.leave(); !left) {
            return std::unexpected(left.error());
        }
        objects.push_back(std::move(object));
    }

    if (const auto left = reader.leave(); !left) {
        return std::unexpected(left.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return objects;
}

struct Udisks::Impl {
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    core::EventLoop& loop;
    std::function<void()> changed;
    dbus::Address bus_address;
    Timeouts timeouts;
    ReconnectBackoff backoff;
    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<DbusLoop> bus;
    bool unavailable_logged{false};
    bool ever_connected{false};
    std::vector<UdisksObject> objects;
    std::vector<Volume> volumes;

    core::EventLoop::SourceId settle{0};
    // New devices waiting for their file system; each entry fails its caller on bus loss.
    std::map<core::EventLoop::SourceId, std::function<void(const std::string&)>> probes;

    Impl(core::EventLoop& event_loop, std::function<void()> on_change,
         std::chrono::milliseconds reconnect_initial, std::chrono::milliseconds reconnect_max,
         Timeouts limits)
        : loop{event_loop},
          changed{std::move(on_change)},
          timeouts{limits},
          backoff{"udisks", reconnect_initial, reconnect_max} {}

    ~Impl() {
        *alive = false;
        loop.remove(settle);
        backoff.cancel(loop);
        for (const auto& [probe, fail] : probes) {
            loop.remove(probe);
        }
        bus.reset();
        connection.reset();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] bool available() const noexcept {
        return connection != nullptr && !connection->lost() && bus != nullptr && !bus->lost();
    }

    void sync() const {
        if (bus) {
            bus->sync();
        }
    }

    void log_unavailable(std::string_view reason) {
        if (unavailable_logged) {
            return;
        }
        unavailable_logged = true;
        log::warn("udisks: no system bus or udisks2 ({}): disks are not mounted from Nordend",
                  reason);
    }

    void clear_objects() {
        objects.clear();
        if (!volumes.empty()) {
            volumes.clear();
            if (changed) {
                const std::function<void()> on_change = changed;
                on_change();
            }
        }
    }

    void fail_probes(std::string_view reason) {
        if (probes.empty()) {
            return;
        }
        const std::shared_ptr<bool> guard = alive;
        auto pending = std::move(probes);
        probes.clear();
        for (const auto& [id, fail] : pending) {
            loop.remove(id);
        }
        const std::string error =
            reason.empty() ? std::string{"connection lost"} : std::string{reason};
        for (const auto& [id, fail] : pending) {
            fail(error);
            if (!*guard) {
                return;
            }
        }
    }

    void on_connect_failed(std::string_view reason) {
        if (!ever_connected) {
            log_unavailable(reason);
            return;
        }
        backoff.note_attempt_failed(reason);
        retry();
    }

    void on_bus_lost() {
        const std::shared_ptr<bool> guard = alive;
        const std::string reason = connection ? std::string{connection->last_error().reason}
                                              : std::string{"connection lost"};
        loop.remove(settle);
        settle = 0;
        fail_probes(reason);
        if (!*guard) {
            return;
        }
        if (!ever_connected) {
            log_unavailable(reason);
            return;
        }
        backoff.note_lost(reason);
        clear_objects();
        if (!*guard) {
            return;
        }
        retry();
    }

    void retry() {
        if (!ever_connected || bus_address.target.empty()) {
            return;
        }
        backoff.schedule(loop, alive, [this] {
            bus.reset();
            connection.reset();
            connect();
        });
    }

    void on_name_owner_changed(const dbus::ReceivedMessage& message) {
        if (!ever_connected || message.header().signature != "sss") {
            return;
        }
        dbus::Reader reader = message.reader();
        const auto name = reader.string();
        const auto old_owner = reader.string();
        const auto new_owner = reader.string();
        if (!name || !old_owner || !new_owner || !reader.finish() || *name != kService) {
            return;
        }
        loop.remove(settle);
        settle = 0;
        if (new_owner->empty()) {
            clear_objects();
            return;
        }
        read_objects();
    }

    std::expected<void, dbus::Error> add_matches() {
        // Disks plugged in, unplugged, mounted, unmounted: whatever udisks2 says, read again.
        dbus::MatchRule rule;
        rule.sender = std::string{kService};
        if (const auto sub =
                connection->add_match(std::move(rule),
                                      [this, guard = alive](const dbus::ReceivedMessage&) {
                                          if (*guard) {
                                              read_objects_soon();
                                          }
                                      });
            !sub) {
            return std::unexpected(sub.error());
        }
        dbus::MatchRule owner_rule;
        owner_rule.sender = std::string{kBusService};
        owner_rule.path = std::string{kBusPath};
        owner_rule.interface = std::string{kBusService};
        owner_rule.member = "NameOwnerChanged";
        owner_rule.arg0 = std::string{kService};
        owner_rule.has_arg0 = true;
        if (const auto sub =
                connection->add_match(std::move(owner_rule),
                                      [this, guard = alive](const dbus::ReceivedMessage& message) {
                                          if (*guard) {
                                              on_name_owner_changed(message);
                                          }
                                      });
            !sub) {
            return std::unexpected(sub.error());
        }
        return {};
    }

    void connect() {
        auto conn = dbus::Connection::connect(bus_address, {.default_call_timeout = timeouts.call});
        if (!conn) {
            on_connect_failed(conn.error().reason);
            return;
        }
        connection = std::move(*conn);
        if (const auto matched = add_matches(); !matched) {
            connection.reset();
            on_connect_failed(matched.error().reason);
            return;
        }
        connection->set_ready_handler([this, guard = alive] {
            if (*guard) {
                backoff.note_ready();
            }
        });
        bus = std::make_unique<DbusLoop>(loop, *connection, "udisks", /*log_loss=*/false);
        bus->set_lost_handler([this, guard = alive] {
            if (*guard) {
                on_bus_lost();
            }
        });
        read_objects();
    }

    void read_objects() {
        if (!available()) {
            return;  // a read asked for just before the bus went away
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = kManagerPath,
            .interface = kObjectManager,
            .member = "GetManagedObjects",
        };
        const auto sent = connection->call(
            params,
            [this, guard = alive](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply) {
                    if (is_service_unavailable(reply.error())) {
                        if (!ever_connected) {
                            log_unavailable(error_text(reply.error()));
                        }
                    } else if (reply.error().kind != dbus::CallErrorKind::disconnected) {
                        log::warn("udisks: {}", error_text(reply.error()));
                    }
                    return;
                }
                ever_connected = true;
                std::expected<std::vector<UdisksObject>, dbus::Error> parsed =
                    parse_managed_objects(reply->view);
                if (!parsed) {
                    log::warn("udisks: malformed GetManagedObjects reply ({})",
                              parsed.error().reason);
                    return;
                }
                objects = std::move(*parsed);
                std::vector<Volume> fresh = volumes_from(objects);
                if (fresh != volumes) {
                    volumes = std::move(fresh);
                    if (changed) {
                        const std::function<void()> on_change = changed;
                        on_change();
                    }
                }
            });
        if (!sent) {
            log::warn("udisks: {}", sent.error().reason);
            return;
        }
        sync();
    }

    void read_objects_soon() {
        if (settle != 0) {
            return;
        }
        settle = loop.add_timer(kSettle, std::chrono::milliseconds{0}, [this, guard = alive] {
            if (!*guard) {
                return;
            }
            settle = 0;
            read_objects();
        });
    }

    // Lets a loop device go; it may be gone already (autoclear took it with the mount).
    void delete_loop(const std::string& path, Done then) const {
        if (!available()) {
            then(core::tr("udisks2 is not running"));
            return;
        }
        dbus::Writer body;
        if (!write_empty_options(body)) {
            then({});
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = path,
            .interface = kLoop,
            .member = "Delete",
        };
        auto finish = std::make_shared<Done>(std::move(then));
        const auto sent = connection->call(
            params, body,
            [guard = alive, path,
             finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply && !no_filesystem(reply.error())) {
                    log::debug("udisks: {} not deleted: {}", path, error_text(reply.error()));
                }
                const std::string error =
                    (!reply && reply.error().kind == dbus::CallErrorKind::disconnected)
                        ? readable(reply.error())
                        : std::string{};
                (*finish)(error);
            });
        if (!sent) {
            log::debug("udisks: {} not deleted: {}", path, sent.error().reason);
            (*finish)(std::string{sent.error().reason});
            return;
        }
        sync();
    }

    void set_autoclear(const std::string& path) const {
        if (!available()) {
            return;
        }
        dbus::Writer body;
        if (!body.boolean(true) || !write_empty_options(body)) {
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = path,
            .interface = kLoop,
            .member = "SetAutoclear",
        };
        const auto sent = connection->call(
            params, body,
            [guard = alive, path](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply) {
                    log::debug("udisks: no autoclear on {}: {}", path, error_text(reply.error()));
                }
            });
        if (sent) {
            sync();
        }
    }

    using MountDone =
        std::function<void(const std::filesystem::path& where, const std::string& error)>;

    // Where another program has mounted volume.
    void find_mount(const std::string& volume, MountDone done) const {
        dbus::Writer body;
        if (!body.string(kFilesystem)) {
            done({}, core::translatable("already mounted"));
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = volume,
            .interface = kProperties,
            .member = "GetAll",
        };
        auto finish = std::make_shared<MountDone>(std::move(done));
        const auto sent = connection->call(
            params, body,
            [guard = alive, finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                UdisksObject object;
                if (reply && reply->header().signature == "a{sv}") {
                    dbus::Reader reader = reply->reader();
                    if (read_filesystem_properties(reader, object) &&
                        !object.mount_points.empty()) {
                        (*finish)(object.mount_points.front(), {});
                        return;
                    }
                }
                (*finish)({}, core::translatable("already mounted"));
            });
        if (!sent) {
            (*finish)({}, core::translatable("already mounted"));
            return;
        }
        sync();
    }

    // Tried up to `tries` times: a device udisks2 is still probing has no Filesystem yet.
    void mount_volume(const std::string& volume, int tries, MountDone done) {
        if (!available()) {
            done({}, core::tr("udisks2 is not running"));
            return;
        }
        dbus::Writer body;
        if (const auto ok = write_empty_options(body); !ok) {
            done({}, std::string{ok.error().reason});
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = volume,
            .interface = kFilesystem,
            .member = "Mount",
            .timeout = timeouts.slow,
        };
        auto finish = std::make_shared<MountDone>(std::move(done));
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, volume, tries,
             finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (reply) {
                    const auto where = read_single_string(*reply);
                    if (!where) {
                        (*finish)({}, "invalid udisks2 reply");
                        return;
                    }
                    (*finish)(*where, {});
                    return;
                }
                if (reply.error().name.ends_with(".AlreadyMounted")) {
                    find_mount(volume, std::move(*finish));
                    return;
                }
                if (no_filesystem(reply.error()) && tries > 1) {
                    auto id = std::make_shared<core::EventLoop::SourceId>(0);
                    *id = loop.add_timer(kProbeWait, std::chrono::milliseconds{0},
                                         [this, guard, volume, tries, finish, id] {
                                             if (!*guard) {
                                                 return;
                                             }
                                             probes.erase(*id);
                                             mount_volume(volume, tries - 1, std::move(*finish));
                                         });
                    probes.emplace(*id,
                                   [finish](const std::string& error) { (*finish)({}, error); });
                    return;
                }
                (*finish)({}, no_filesystem(reply.error())
                                  ? std::string{core::tr("no file system Nordend can open")}
                                  : readable(reply.error()));
            });
        if (!sent) {
            (*finish)({}, std::string{sent.error().reason});
            return;
        }
        sync();
    }

    // Mounts the new loop device at path; on any failure the loop goes. Mounted, it is set to go
    // away by itself when unmounted.
    void mount_loop(const std::string& path, MountDone done) {
        mount_volume(path, kProbeTries,
                     [this, guard = alive, path, done = std::move(done)](
                         const std::filesystem::path& where, const std::string& error) {
                         if (!*guard) {
                             return;
                         }
                         if (!error.empty()) {
                             delete_loop(path,
                                         [done, error](const std::string&) { done({}, error); });
                             return;
                         }
                         set_autoclear(path);
                         done(where, {});
                     });
    }

    // For methods that take only options and return nothing.
    void call_plain(const std::string& path, std::string_view interface, std::string_view member,
                    Done done) const {
        if (!available()) {
            done(core::tr("udisks2 is not running"));
            return;
        }
        dbus::Writer body;
        if (const auto ok = write_empty_options(body); !ok) {
            done(std::string{ok.error().reason});
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = path,
            .interface = interface,
            .member = member,
            .timeout = timeouts.slow,
        };
        auto finish = std::make_shared<Done>(std::move(done));
        const auto sent = connection->call(
            params, body,
            [guard = alive, finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                // NotMounted: unmounted already, the list is behind.
                const bool worked = reply || reply.error().name.ends_with(".Error.NotMounted");
                (*finish)(worked ? std::string{} : readable(reply.error()));
            });
        if (!sent) {
            (*finish)(std::string{sent.error().reason});
            return;
        }
        sync();
    }

    void unmount_volume(const std::string& volume, Done done) const {
        call_plain(volume, kFilesystem, "Unmount", std::move(done));
    }

    struct Release {
        std::vector<std::string> mounted;
        std::vector<std::string> unlocked;
    };

    // Unmounts, then locks; the first failure stops it.
    void release(Release steps, Done done) const {
        const bool unmounts = !steps.mounted.empty();
        std::vector<std::string>& next = unmounts ? steps.mounted : steps.unlocked;
        if (next.empty()) {
            done({});
            return;
        }
        const std::string path = std::move(next.front());
        next.erase(next.begin());
        call_plain(path, unmounts ? kFilesystem : kEncrypted, unmounts ? "Unmount" : "Lock",
                   [this, guard = alive, steps = std::move(steps),
                    done = std::move(done)](const std::string& error) {
                       if (!*guard) {
                           return;
                       }
                       if (!error.empty()) {
                           done(error);
                           return;
                       }
                       release(steps, done);
                   });
    }

    [[nodiscard]] std::vector<std::string> mounted_on_drive(const std::string& volume) const {
        std::vector<std::string> mounted;
        for (const Volume* other : on_same_drive(volumes, volume)) {
            mounted.push_back(other->object);
        }
        return mounted;
    }

    void power_off(const std::string& drive, Done done) const {
        if (drive == "/") {
            done({});  // nothing to power off
            return;
        }
        if (!available()) {
            done(core::tr("udisks2 is not running"));
            return;
        }
        const UdisksObject* const obj = object(drive);
        if (obj == nullptr) {
            done({});
            return;
        }
        dbus::Writer body;
        if (const auto ok = write_empty_options(body); !ok) {
            done(std::string{ok.error().reason});
            return;
        }
        const bool power_off = obj->can_power_off;
        const dbus::CallParams params{
            .destination = kService,
            .path = drive,
            .interface = kDrive,
            .member = power_off ? "PowerOff" : "Eject",
        };
        auto finish = std::make_shared<Done>(std::move(done));
        const auto sent = connection->call(
            params, body,
            [guard = alive, finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (reply) {
                    (*finish)({});
                } else if (reply.error().kind == dbus::CallErrorKind::remote &&
                           reply.error().name.ends_with(".DeviceBusy")) {
                    // PowerOff answers DeviceBusy while anything else on the drive
                    // is mounted or unlocked (a file system not listed, a LUKS
                    // container, a drive of the same device). Pass its reason on:
                    // "in use" would mean files left open.
                    (*finish)(power_off_refusal(reply.error().message));
                } else {
                    (*finish)(readable(reply.error()));
                }
            });
        if (!sent) {
            (*finish)(std::string{sent.error().reason});
            return;
        }
        sync();
    }

    [[nodiscard]] const UdisksObject* object(const std::string& path) const {
        const auto it = std::ranges::find(objects, path, &UdisksObject::path);
        return it == objects.end() ? nullptr : &*it;
    }
};

Udisks::Udisks(core::EventLoop& loop, std::function<void()> changed)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), kDefaultReconnectInitial,
                                   kDefaultReconnectMax, Timeouts{})} {
    const std::expected<dbus::Address, dbus::Error> address = dbus::system_bus_address();
    if (!address) {
        impl_->log_unavailable(address.error().reason);
        return;
    }
    impl_->bus_address = *address;
    impl_->connect();
}

Udisks::Udisks(core::EventLoop& loop, std::function<void()> changed,
               const dbus::Address& bus_address, std::chrono::milliseconds reconnect_initial,
               std::chrono::milliseconds reconnect_max, Timeouts timeouts)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), reconnect_initial, reconnect_max,
                                   timeouts)} {
    impl_->bus_address = bus_address;
    impl_->connect();
}

Udisks::~Udisks() = default;

bool Udisks::available() const noexcept { return impl_->available(); }

const std::vector<Volume>& Udisks::volumes() const noexcept { return impl_->volumes; }

void Udisks::mount(
    const std::string& volume,
    std::function<void(const std::filesystem::path& where, const std::string& error)> done) {
    // Not listed: just unlocked, udisks2 may still be probing it.
    const bool listed = std::ranges::contains(impl_->volumes, volume, &Volume::object);
    impl_->mount_volume(volume, listed ? 1 : kProbeTries, std::move(done));
}

void Udisks::unmount(const std::string& volume, Done done) {
    impl_->unmount_volume(volume, std::move(done));
}

void Udisks::mount_image(
    const std::filesystem::path& file,
    std::function<void(const std::filesystem::path& where, const std::string& error)> done) {
    if (!available()) {
        done({}, core::tr("udisks2 is not running"));
        return;
    }
    std::error_code error;
    const std::filesystem::path real = std::filesystem::canonical(file, error);
    if (error) {
        done({}, error.message());
        return;
    }
    const auto known = std::ranges::find(impl_->volumes, real, &Volume::image);
    if (known != impl_->volumes.end()) {
        if (known->mount_point) {
            done(*known->mount_point, {});
        } else {
            mount(known->object, std::move(done));
        }
        return;
    }
    // Opened here, read-only: udisks2 gets the file itself, never a path to open as root.
    const dbus::UniqueFd image{::open(real.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK)};
    if (!image) {
        done({}, std::strerror(errno));
        return;
    }
    dbus::Writer body;
    if (const auto ok = body.unix_fd(image.get()); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    if (const auto ok = body.open_array("{sv}"); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    if (const auto ok = write_bool_option(body, "read-only", true); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    if (const auto ok = write_bool_option(body, "no-part-scan", true); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    if (const auto ok = body.close(); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    const dbus::CallParams params{
        .destination = kService,
        .path = kManagerObject,
        .interface = kManager,
        .member = "LoopSetup",
    };
    // Connection::call() duplicates the descriptor (F_DUPFD_CLOEXEC); `image` closes at return.
    using MountDone =
        std::function<void(const std::filesystem::path& where, const std::string& error)>;
    auto finish = std::make_shared<MountDone>(std::move(done));
    const auto sent =
        impl_->connection->call(params, body,
                                [this, guard = impl_->alive, finish](
                                    std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                                    if (!*guard) {
                                        return;
                                    }
                                    if (!reply) {
                                        (*finish)({}, readable(reply.error()));
                                        return;
                                    }
                                    const auto loop = read_single_object_path(*reply);
                                    if (!loop) {
                                        (*finish)({}, "invalid udisks2 reply");
                                        return;
                                    }
                                    impl_->mount_loop(*loop, std::move(*finish));
                                });
    if (!sent) {
        (*finish)({}, std::string{sent.error().reason});
        return;
    }
    impl_->sync();
}

void Udisks::eject(const std::string& volume, Done done) {
    if (!available()) {
        done(core::tr("udisks2 is not running"));
        return;
    }
    const auto it = std::ranges::find(impl_->volumes, volume, &Volume::object);
    if (it == impl_->volumes.end()) {
        done(core::tr("it is gone already"));
        return;
    }
    Impl::Release steps{.mounted = impl_->mounted_on_drive(volume),
                        .unlocked = unlocked_on_drive(impl_->objects, *it)};
    const bool image = !it->image.empty();
    const std::string loop = it->encrypted.empty() ? volume : it->encrypted;
    const std::string last = image ? loop : it->drive;
    impl_->release(std::move(steps), [this, guard = impl_->alive, image, last,
                                      done = std::move(done)](const std::string& error) {
        if (!*guard) {
            return;
        }
        if (!error.empty()) {
            done(error);
        } else if (image) {
            impl_->delete_loop(last, done);
        } else {
            impl_->power_off(last, done);
        }
    });
}

void Udisks::unlock(const std::string& volume, std::string_view passphrase, Unlocked done) {
    if (!available()) {
        done({}, core::tr("udisks2 is not running"));
        return;
    }
    if (passphrase.empty()) {
        done({}, core::translatable("wrong passphrase"));  // udisks2 would look in crypttab
        return;
    }
    // Writer, Message and the send queue zero their buffers.
    dbus::Writer body;
    if (const auto ok = body.string(passphrase); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    if (const auto ok = write_empty_options(body); !ok) {
        done({}, std::string{ok.error().reason});
        return;
    }
    const dbus::CallParams params{
        .destination = kService,
        .path = volume,
        .interface = kEncrypted,
        .member = "Unlock",
        .timeout = impl_->timeouts.slow,
    };
    auto finish = std::make_shared<Unlocked>(std::move(done));
    const auto sent = impl_->connection->call(
        params, body,
        [guard = impl_->alive,
         finish](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
            if (!*guard) {
                return;
            }
            if (!reply) {
                (*finish)({}, is_wrong_passphrase(reply.error())
                                  ? std::string{core::translatable("wrong passphrase")}
                                  : readable(reply.error()));
                return;
            }
            const auto cleartext = read_single_object_path(*reply);
            if (!cleartext) {
                (*finish)({}, "invalid udisks2 reply");
                return;
            }
            (*finish)(*cleartext, {});
        });
    if (!sent) {
        (*finish)({}, std::string{sent.error().reason});
        return;
    }
    impl_->sync();
}

void Udisks::lock(const std::string& encrypted, Done done) {
    Impl::Release steps{.mounted = {}, .unlocked = {encrypted}};
    for (const Volume& volume : impl_->volumes) {
        if (volume.encrypted == encrypted && volume.is_mounted()) {
            steps.mounted.push_back(volume.object);
        }
    }
    impl_->release(std::move(steps), std::move(done));
}

}  // namespace nordend::platform
