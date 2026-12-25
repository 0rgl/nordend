#include "nordend/platform/volumes.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <utility>

#include "nordend/core/i18n.hpp"

namespace nordend::platform {
namespace {

constexpr double kGigabyte = 1e9;
constexpr double kTerabyte = 1e12;

const UdisksObject* find(const std::vector<UdisksObject>& objects, const std::string& path) {
    const auto it = std::ranges::find(objects, path, &UdisksObject::path);
    return it == objects.end() ? nullptr : &*it;
}

bool is_luks(const UdisksObject& object) {
    return object.block && object.id_usage == "crypto" && object.id_type == "crypto_LUKS";
}

bool is_unlocked(const std::vector<UdisksObject>& objects, const UdisksObject& luks) {
    return std::ranges::contains(objects, luks.path, &UdisksObject::crypto_backing_device);
}

// The LUKS Block an unlocked volume comes from, or null.
const UdisksObject* luks_behind(const std::vector<UdisksObject>& objects,
                                const UdisksObject& object) {
    const UdisksObject* const backing = find(objects, object.crypto_backing_device);
    return backing != nullptr && is_luks(*backing) ? backing : nullptr;
}

}  // namespace

std::string size_name(std::uint64_t bytes) {
    const auto value = static_cast<double>(bytes);
    if (value >= kTerabyte) {
        return core::trf("{:.1f} TB Volume", value / kTerabyte);
    }
    if (value >= kGigabyte) {
        return core::trf("{:.0f} GB Volume", value / kGigabyte);
    }
    return core::trf("{:.0f} MB Volume", std::max(1.0, std::round(value / 1e6)));
}

namespace {

// Its label; a disc image without one: its file's name; else its size, as GNOME says it.
std::string volume_name(const UdisksObject& object, const UdisksObject& on_disk, bool image) {
    if (!object.id_label.empty()) {
        return object.id_label;
    }
    if (image) {
        return on_disk.backing_file.filename().string();
    }
    return size_name(object.size);
}

}  // namespace

std::vector<Volume> volumes_from(const std::vector<UdisksObject>& objects) {
    std::vector<Volume> volumes;
    const auto add = [&](const UdisksObject& object, const UdisksObject* luks, bool locked) {
        if (object.hint_ignore) {
            return;
        }
        const UdisksObject& on_disk = luks != nullptr ? *luks : object;
        const UdisksObject* const drive = find(objects, on_disk.drive);
        const bool image = on_disk.loop && !on_disk.backing_file.empty();
        const bool external =
            image || (drive != nullptr && drive->drive_interface &&
                      (drive->removable || drive->ejectable || drive->connection_bus == "usb" ||
                       drive->connection_bus == "sdio" || drive->connection_bus == "ieee1394"));
        const bool mounted = !object.mount_points.empty();
        if (object.hint_system && !external && !mounted) {
            return;  // another system's partition, the EFI one...
        }
        volumes.push_back(
            {.object = object.path,
             .device = object.device,
             .name = volume_name(object, on_disk, image),
             .drive = on_disk.drive,
             .external = external,
             .mount_point = mounted ? std::optional{object.mount_points.front()} : std::nullopt,
             .image = image ? on_disk.backing_file : std::filesystem::path{},
             .uuid = object.id_uuid,
             .locked = locked,
             .encrypted = luks != nullptr ? luks->path : std::string{},
             .mount_points = object.mount_points});
    };
    for (const UdisksObject& object : objects) {
        if (object.block && object.filesystem && object.id_usage == "filesystem") {
            add(object, luks_behind(objects, object), false);
        }
    }
    for (const UdisksObject& object : objects) {
        if (!is_luks(object)) {
            continue;
        }
        if (!is_unlocked(objects, object)) {
            add(object, nullptr, true);
        } else if (!std::ranges::contains(volumes, object.path, &Volume::encrypted)) {
            add(object, &object, false);  // LVM, swap or nothing inside
        }
    }
    std::ranges::sort(volumes, {}, &Volume::name);
    return volumes;
}

std::vector<fs::Place> with_volumes(std::vector<fs::Place> places,
                                    const std::vector<Volume>& volumes) {
    for (fs::Place& place : places) {
        // The file system's entry is no disk to unmount or eject, whatever is mounted at "/".
        if (place.section != fs::Place::Section::drives || !place.key.empty()) {
            continue;
        }
        const auto volume = std::ranges::find_if(volumes, [&place](const Volume& candidate) {
            return candidate.mounted_at(place.path);
        });
        if (volume != volumes.end()) {
            const bool image = !volume->image.empty();
            place.disk = {.volume = volume->object,
                          .mounted = true,
                          .ejectable = volume->external,
                          .image = image,
                          .uuid = volume->uuid,
                          .encrypted = volume->encrypted,
                          .drive = volume->drive};
            if (image) {
                place.icon = "disc";
            } else if (volume->external) {
                place.icon = "usb";
            }
        }
    }
    for (const Volume& volume : volumes) {
        if (volume.is_mounted()) {
            continue;  // listed from the mount table, where it is mounted
        }
        std::string_view icon = volume.external ? "usb" : "database-off";  // literals: they last
        if (!volume.image.empty()) {
            icon = "disc";
        }
        if (volume.locked) {
            icon = "lock";
        }
        places.push_back({.section = fs::Place::Section::drives,
                          .label = volume.name,
                          .path = {},
                          .icon = icon,
                          .disk = {.volume = volume.object,
                                   .mounted = false,
                                   .ejectable = volume.external,
                                   .image = !volume.image.empty(),
                                   .uuid = volume.uuid,
                                   .locked = volume.locked,
                                   .encrypted = volume.encrypted,
                                   .drive = volume.drive}});
    }
    return places;
}

std::vector<const Volume*> on_same_drive(const std::vector<Volume>& volumes,
                                         const std::string& volume) {
    const auto it = std::ranges::find(volumes, volume, &Volume::object);
    std::vector<const Volume*> found;
    if (it == volumes.end()) {
        return found;
    }
    for (const Volume& other : volumes) {
        const bool same = &other == &*it || (it->drive != "/" && other.drive == it->drive);
        if (same && other.is_mounted()) {
            found.push_back(&other);
        }
    }
    return found;
}

std::vector<std::string> unlocked_on_drive(const std::vector<UdisksObject>& objects,
                                           const Volume& volume) {
    std::vector<std::string> found;
    for (const UdisksObject& object : objects) {
        const bool same = object.path == volume.encrypted ||
                          (volume.drive != "/" && object.drive == volume.drive);
        if (same && is_luks(object) && is_unlocked(objects, object)) {
            found.push_back(object.path);
        }
    }
    return found;
}

std::string power_off_refusal(std::string_view message) {
    if (const std::size_t colon = message.rfind(": "); colon != std::string_view::npos) {
        message.remove_prefix(colon + 2);
    }
    std::string reason{message};
    if (reason.empty()) {
        return core::translatable("in use");
    }
    if (reason.front() >= 'A' && reason.front() <= 'Z') {
        reason.front() = static_cast<char>(reason.front() - 'A' + 'a');
    }
    return reason;
}

}  // namespace nordend::platform
