#pragma once

#include <chrono>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/volumes.hpp"

namespace nordend::platform {

// Parses an org.freedesktop.DBus.ObjectManager.GetManagedObjects reply (`a{oa{sa{sv}}}`).
// Properties with an unexpected variant type are skipped and keep their defaults; structural
// wire errors reject the whole reply.
[[nodiscard]] std::expected<std::vector<UdisksObject>, dbus::Error> parse_managed_objects(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// udisks2 on the system bus (ROADMAP 7.3): the file systems on the disks, kept current as disks
// come and go, and mounting, unmounting and powering them off. Every call is asynchronous: the
// bus's socket is watched by the loop, and answers come back on the loop thread. Without a system
// bus or udisks2 at start, available() is false and nothing else happens. After losing a working
// connection, reconnects with exponential backoff and re-reads all objects; also tracks udisks2
// restarts via NameOwnerChanged.
//
// Loop thread only. Must not outlive the loop.
class Udisks {
public:
    static constexpr std::chrono::milliseconds kDefaultReconnectInitial{std::chrono::seconds{1}};
    static constexpr std::chrono::milliseconds kDefaultReconnectMax{std::chrono::seconds{30}};

    // slow: mounting, unmounting, unlocking and locking, which may wait for a password or for
    // unwritten data.
    struct Timeouts {
        std::chrono::milliseconds call{std::chrono::seconds{25}};
        std::chrono::milliseconds slow{std::chrono::minutes{5}};
    };

    // changed runs when volumes() changed.
    Udisks(core::EventLoop& loop, std::function<void()> changed);
    // Connects to an explicit D-Bus address (for tests on a private dbus-daemon).
    Udisks(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
           std::chrono::milliseconds reconnect_initial, std::chrono::milliseconds reconnect_max,
           Timeouts timeouts);

    Udisks(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
           std::chrono::milliseconds reconnect_initial = kDefaultReconnectInitial,
           std::chrono::milliseconds reconnect_max = kDefaultReconnectMax)
        : Udisks(loop, std::move(changed), bus_address, reconnect_initial, reconnect_max,
                 Timeouts{}) {}

    ~Udisks();

    Udisks(const Udisks&) = delete;
    Udisks& operator=(const Udisks&) = delete;
    Udisks(Udisks&&) = delete;
    Udisks& operator=(Udisks&&) = delete;

    [[nodiscard]] bool available() const noexcept;

    [[nodiscard]] const std::vector<Volume>& volumes() const noexcept;

    // An error is udisks2's message, made readable; empty when it worked.
    using Done = std::function<void(const std::string& error)>;

    // Mounts volume where udisks2 puts it (/run/media/USER/LABEL); done gets that folder. Waits
    // for a volume just unlocked while udisks2 probes it.
    void mount(
        const std::string& volume,
        std::function<void(const std::filesystem::path& where, const std::string& error)> done);

    void unmount(const std::string& volume, Done done);

    // Mounts a disc image (.iso): udisks2 sets up a read-only loop device on it (from the file
    // opened here, so udisks2 never opens a path of ours), the kernel reads the file system, and
    // the loop goes away by itself once unmounted. An image mounted already is not set up again:
    // done gets its folder.
    void mount_image(
        const std::filesystem::path& file,
        std::function<void(const std::filesystem::path& where, const std::string& error)> done);

    // Unlocks a LUKS volume; done gets the object to mount, or an error ("wrong passphrase").
    using Unlocked = std::function<void(const std::string& cleartext, const std::string& error)>;
    void unlock(const std::string& volume, std::string_view passphrase, Unlocked done);

    // Unmounts the file system on a LUKS volume (Volume::encrypted), then locks it.
    void lock(const std::string& encrypted, Done done);

    // Unmounts and locks everything on volume's drive, then powers it off (or ejects its medium).
    // A disc image is unmounted and its loop device let go.
    void eject(const std::string& volume, Done done);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nordend::platform
