#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/fs/places.hpp"

// Disks as udisks2 describes them (ROADMAP 7.3), and the sidebar's places they become. Plain data
// and pure functions: Udisks fills them from D-Bus, tests from tables.
namespace nordend::platform {

// One object of udisks2's object manager, with the properties the sidebar needs.
struct UdisksObject {
    std::string path;  // the D-Bus object path

    // org.freedesktop.UDisks2.Block
    bool block{false};
    std::string device;  // "/dev/sdb1"
    std::uint64_t size{0};
    std::string id_usage;  // "filesystem", "crypto", "other"...
    std::string id_type;   // "ext4", "crypto_LUKS"...
    std::string id_label;
    std::string id_uuid;  // the file system's UUID; empty when it has none
    bool hint_ignore{false};
    bool hint_system{false};
    std::string drive;  // the Drive's object path; "/" for none
    bool read_only{false};
    std::string crypto_backing_device{"/"};  // of an unlocked volume: the encrypted Block

    // org.freedesktop.UDisks2.Filesystem
    bool filesystem{false};
    std::vector<std::filesystem::path> mount_points;

    // org.freedesktop.UDisks2.Drive
    bool drive_interface{false};
    bool removable{false};
    bool ejectable{false};
    bool can_power_off{false};
    std::string connection_bus;  // "usb", "sdio", "ieee1394", "" for internal ones

    // org.freedesktop.UDisks2.Loop: a loop device and the file behind it (a mounted .iso)
    bool loop{false};
    std::filesystem::path backing_file;
};

// A file system the sidebar can show, or a locked LUKS volume that holds one.
struct Volume {
    std::string object;  // its Block's object path
    std::string device;
    std::string name;      // its label, else "466 GB Volume"
    std::string drive;     // the Drive's object path; "/" for none
    bool external{false};  // the drive can be unplugged (removable, USB, SD, FireWire)
    std::optional<std::filesystem::path> mount_point;  // the first one
    std::filesystem::path image;  // a disc image's file, on a loop device; empty for a disk
    std::string uuid{};           // NOLINT(readability-redundant-member-init): GCC wants one
                                  // for designated initializers that leave it out
    bool locked{false};           // a LUKS volume that needs its passphrase first
    std::string encrypted{};      // NOLINT(readability-redundant-member-init): as uuid. Unlocked:
                                  // the LUKS Block it comes from (object itself when no file
                                  // system does)
    // All mount points of this file system (udisks2 may report more than one).
    std::vector<std::filesystem::path> mount_points{};  // NOLINT(readability-redundant-member-init)

    [[nodiscard]] bool mounted_at(const std::filesystem::path& path) const {
        if (!mount_points.empty()) {
            return std::ranges::find(mount_points, path) != mount_points.end();
        }
        return mount_point && *mount_point == path;
    }

    [[nodiscard]] bool is_mounted() const noexcept {
        return mount_point.has_value() || !mount_points.empty();
    }

    bool operator==(const Volume&) const = default;
};

// "466 GB Volume", "1.0 TB Volume" (decimal units, as GNOME names a disk without a label).
[[nodiscard]] std::string size_name(std::uint64_t bytes);

// The file systems worth showing: a Block with a Filesystem, not to be ignored, whose usage is a
// file system; the system's own (internal, not removable) only while mounted. A disc image on a
// loop device is shown as one that ejects, named after its label or else its file.
[[nodiscard]] std::vector<Volume> volumes_from(const std::vector<UdisksObject>& objects);

// The places with the volumes in: a mounted disk's place (from the mount table) learns its
// volume and whether it ejects; a volume not mounted is added to the devices, without a path.
[[nodiscard]] std::vector<fs::Place> with_volumes(std::vector<fs::Place> places,
                                                  const std::vector<Volume>& volumes);

// The file systems to unmount before the drive of volume can be powered off: every mounted
// volume on the same drive (volume itself alone when it has none).
[[nodiscard]] std::vector<const Volume*> on_same_drive(const std::vector<Volume>& volumes,
                                                       const std::string& volume);

// The LUKS volumes to lock before the drive of volume can be powered off.
[[nodiscard]] std::vector<std::string> unlocked_on_drive(const std::vector<UdisksObject>& objects,
                                                         const Volume& volume);

// Why udisks2 would not power a drive off, from its DeviceBusy message: the part after the last
// ": " ("encrypted device /dev/sdb2 is unlocked"), or "in use" when there is none.
[[nodiscard]] std::string power_off_refusal(std::string_view message);

}  // namespace nordend::platform
