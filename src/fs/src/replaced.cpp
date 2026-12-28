#include "replaced.hpp"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <format>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {
namespace {

std::error_code last_error() { return {errno, std::generic_category()}; }

std::error_code is_folder_error() { return std::make_error_code(std::errc::is_a_directory); }

std::optional<struct stat> status_of(const std::filesystem::path& path) {
    struct stat info{};
    if (lstat(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return info;
}

bool is_folder(const std::filesystem::path& path) {
    const std::optional<struct stat> info = status_of(path);
    return info && S_ISDIR(info->st_mode);
}

bool missing(const std::error_code& error) { return error == std::errc::no_such_file_or_directory; }

std::error_code rename_new(const std::filesystem::path& from, const std::filesystem::path& to) {
    return rename_new_at(AT_FDCWD, from, to);
}

bool writable(const std::filesystem::path& folder) {
    return faccessat(AT_FDCWD, folder.c_str(), W_OK | X_OK, AT_EACCESS) == 0;
}

// Whether top_trash(top) would find or make one.
bool can_hold_trash(const std::filesystem::path& top, std::string_view type) {
    const uid_t uid = geteuid();
    const auto own = [uid](const std::filesystem::path& dir) -> std::optional<bool> {
        const std::optional<struct stat> info = status_of(dir);
        if (!info) {
            return std::nullopt;
        }
        return S_ISDIR(info->st_mode) && info->st_uid == uid && writable(dir);
    };
    const std::filesystem::path shared = top / ".Trash";
    if (const std::optional<struct stat> info = status_of(shared);
        info && S_ISDIR(info->st_mode) && (info->st_mode & S_ISVTX) != 0 &&
        own(shared / std::to_string(uid)).value_or(writable(shared))) {
        return true;
    }
    if (const std::optional<bool> mine = own(top / std::format(".Trash-{}", uid))) {
        return *mine;
    }
    // A disk without owners gives every folder its mount's.
    const std::optional<struct stat> info = status_of(top);
    return writable(top) && info && (info->st_uid == uid || !windows_names(type));
}

}  // namespace

FileId id_of(const std::filesystem::path& path) {
    const std::optional<struct stat> info = status_of(path);
    if (!info) {
        return {};
    }
    FileId id{
        .inode = info->st_ino,
        .size = info->st_size,
        .modified = (std::int64_t{info->st_mtim.tv_sec} * 1'000'000'000) + info->st_mtim.tv_nsec};
    // FAT and exFAT number a file anew each time it is looked up after a while.
    struct statfs disk{};
    if (statfs(path.parent_path().c_str(), &disk) == 0 &&
        (disk.f_type == MSDOS_SUPER_MAGIC || disk.f_type == EXFAT_SUPER_MAGIC)) {
        id.inode = 1;
    }
    return id;
}

bool is_still(const std::filesystem::path& path, const FileId& id) {
    return id.inode != 0 && id_of(path) == id;
}

InTrash find_replaced(const KeptFile& file) {
    if (is_still(file.trashed, file.was)) {
        return InTrash::here;
    }
    return status_of(file.trashed.parent_path()) || status_of(file.to) ? InTrash::gone
                                                                       : InTrash::no_disk;
}

std::string no_disk_text(const KeptFile& file) {
    return core::trf("{}: the disk it was on is not there", file.to.filename().string());
}

std::error_code take_back(const KeptFile& file, const std::filesystem::path& place, bool over) {
    if (over && std::rename(file.trashed.c_str(), place.c_str()) != 0) {
        return last_error();
    }
    if (!over) {
        if (const std::error_code error = rename_new(file.trashed, place)) {
            return error;
        }
    }
    unlink(info_file_of(file.trashed).c_str());
    return {};
}

std::error_code exchange(const std::filesystem::path& one, const std::filesystem::path& other) {
    return renameat2(AT_FDCWD, one.c_str(), AT_FDCWD, other.c_str(), RENAME_EXCHANGE) == 0
               ? std::error_code{}
               : last_error();
}

bool no_exchange(const std::error_code& error) {
    return error.category() == std::generic_category() && no_rename_noreplace(error.value());
}

void add_kept(TransferResult& result, std::vector<KeptFile>& files) {
    for (KeptFile& file : files) {
        file.sidecar = &file != &files.front();
        result.kept.push_back(std::move(file));
    }
}

ReplacedFiles::ReplacedFiles(std::filesystem::path home, std::filesystem::path top,
                             std::filesystem::path mount_table)
    : home_{std::move(home)}, top_{std::move(top)}, mount_table_{std::move(mount_table)} {}

ReplacedFiles::Disk ReplacedFiles::look_at(const std::filesystem::path& folder,
                                           std::uint64_t mount) const {
    struct stat here{};
    if (home_.empty() || stat(folder.c_str(), &here) != 0) {
        return {};
    }
    const std::string type = mount_type_of(read_proc_file(mount_table_), here.st_dev);
    if (is_remote_mount_type(type)) {
        return {};
    }
    std::error_code ignored;
    if (!top_.empty()) {
        return {.trash = can_hold_trash(top_, type) ? top_ : std::filesystem::path{}};
    }
    std::filesystem::path home = home_;
    struct stat there{};
    while (stat(home.c_str(), &there) != 0) {
        if (errno != ENOENT || !home.has_relative_path()) {
            return {};
        }
        home = home.parent_path();
    }
    if (there.st_dev == here.st_dev) {
        // On another mount of the same disk a rename between the two fails.
        const bool reached = mount_of(home, ignored) == mount && writable(home);
        return {.trash = reached ? home_ : std::filesystem::path{}, .home = true};
    }
    const std::filesystem::path top = mount_top(folder);
    const bool reached = mount_of(top, ignored) == mount &&
                         is_mount_point_at(AT_FDCWD, top.string()) && can_hold_trash(top, type);
    return {.trash = reached ? top : std::filesystem::path{}};
}

ReplacedFiles::Disk& ReplacedFiles::disk_of(const std::filesystem::path& folder) {
    std::error_code ignored;
    struct stat info{};
    const std::uint64_t mount = mount_of(folder, ignored).value_or(0);
    const dev_t device = stat(folder.c_str(), &info) == 0 ? info.st_dev : 0;
    const auto [it, added] = disks_.try_emplace({device, mount});
    if (added && device != 0) {
        it->second = look_at(folder, mount);
    }
    return it->second;
}

bool ReplacedFiles::keeps(const std::filesystem::path& folder) {
    if (home_.empty()) {
        return false;
    }
    const std::scoped_lock lock{mutex_};
    return !disk_of(folder).trash.empty();
}

std::expected<TrashDir, std::error_code> ReplacedFiles::ready_trash(
    const std::filesystem::path& folder, bool& in_two_steps) {
    const std::scoped_lock lock{mutex_};
    Disk& disk = disk_of(folder);
    in_two_steps = disk.in_two_steps;
    if (disk.trash.empty()) {
        return std::unexpected{std::make_error_code(std::errc::operation_not_supported)};
    }
    if (!disk.ready) {
        if (disk.home) {
            const auto made = ready_home_trash(disk.trash);
            if (!made) {
                return made;
            }
            disk.ready = *made;
        } else {
            std::error_code error;
            disk.ready = top_trash(disk.trash, geteuid(), error);
            if (!disk.ready) {
                return std::unexpected{error};
            }
        }
    }
    return *disk.ready;
}

void ReplacedFiles::cannot_exchange(const std::filesystem::path& folder) {
    const std::scoped_lock lock{mutex_};
    disk_of(folder).in_two_steps = true;
}

std::expected<TrashSlot, std::error_code> ReplacedFiles::fill_slot(
    const TrashDir& trash, const std::filesystem::path& place,
    const std::function<std::error_code(const TrashSlot&)>& fill) {
    const std::string name = place.filename().string();
    const std::string key = (trash.path / name).string();
    std::filesystem::path original;
    int id = 1;
    {
        const std::scoped_lock lock{mutex_};
        if (last_folder_.first != place.parent_path() || last_folder_.second.empty()) {
            std::error_code error;
            last_folder_ = {place.parent_path(),
                            std::filesystem::canonical(place.parent_path(), error)};
            if (error) {
                return std::unexpected{error};
            }
        }
        original = last_folder_.second / name;
        if (const auto it = numbers_.find(key); it != numbers_.end()) {
            id = it->second + 1;
        }
    }
    for (;; ++id) {
        std::expected<TrashSlot, std::error_code> slot = take_slot(trash, original, id);
        if (!slot) {
            return slot;
        }
        const std::error_code error = fill(*slot);
        if (error) {
            unlink(slot->info.c_str());
            if (error == std::errc::file_exists) {
                continue;  // files/ holds one without its info: leave it be
            }
            return std::unexpected{error};
        }
        if (id > 1) {
            const std::scoped_lock lock{mutex_};
            numbers_.insert_or_assign(key, id);
        }
        return slot;
    }
}

std::expected<KeptFile, std::error_code> ReplacedFiles::put(const std::filesystem::path& from,
                                                            const std::filesystem::path& to) {
    const std::filesystem::path folder = to.parent_path();
    KeptFile kept{.from = from, .to = to, .trashed = {}, .was = {}, .there = {}};
    const auto fresh = [&]() -> std::expected<KeptFile, std::error_code> {
        if (const std::error_code error = rename_new(from, to)) {
            return std::unexpected{error};
        }
        return kept;
    };
    const std::optional<struct stat> old = status_of(to);
    if (!old) {
        return fresh();
    }
    if (S_ISDIR(old->st_mode)) {
        return std::unexpected{is_folder_error()};
    }
    bool in_two_steps = false;
    const std::expected<TrashDir, std::error_code> trash = ready_trash(folder, in_two_steps);
    if (!trash) {
        return std::unexpected{trash.error()};
    }
    if (!in_two_steps) {
        const std::expected<TrashSlot, std::error_code> slot = fill_slot(
            *trash, to, [&](const TrashSlot& free) { return rename_new(from, free.item); });
        if (!slot) {
            return std::unexpected{slot.error()};
        }
        std::error_code error = exchange(slot->item, to);
        if (!error && is_folder(slot->item)) {  // made there since
            if (const std::error_code back = exchange(slot->item, to)) {
                return std::unexpected{back};  // it stays in the trash, with its info
            }
            error = is_folder_error();
        }
        if (!error) {
            kept.trashed = slot->item;
            kept.was = id_of(slot->item);
            return kept;
        }
        // The new file back where it was; if it cannot be, it stays in the trash, with its info.
        if (const std::error_code back = rename_new(slot->item, from)) {
            return std::unexpected{back};
        }
        unlink(slot->info.c_str());
        if (missing(error)) {
            return fresh();  // the old one left meanwhile
        }
        if (!no_exchange(error)) {
            return std::unexpected{error};
        }
        cannot_exchange(folder);
    }
    const std::expected<TrashSlot, std::error_code> slot =
        fill_slot(*trash, to, [&](const TrashSlot& free) { return rename_new(to, free.item); });
    if (!slot) {
        return missing(slot.error()) ? fresh() : std::unexpected{slot.error()};
    }
    std::error_code error = is_folder(slot->item) ? is_folder_error() : rename_new(from, to);
    if (error) {
        if (!rename_new(slot->item, to)) {
            unlink(slot->info.c_str());
        }
        return std::unexpected{error};
    }
    kept.trashed = slot->item;
    kept.was = id_of(slot->item);
    return kept;
}

std::expected<std::filesystem::path, std::error_code> ReplacedFiles::swap(
    const std::filesystem::path& trashed, const std::filesystem::path& place) {
    const auto back = [&]() -> std::expected<std::filesystem::path, std::error_code> {
        if (const std::error_code error = rename_new(trashed, place)) {
            return std::unexpected{error};
        }
        unlink(info_file_of(trashed).c_str());
        return std::filesystem::path{};
    };
    const std::optional<struct stat> there = status_of(place);
    if (!there) {
        return back();
    }
    if (S_ISDIR(there->st_mode)) {
        return std::unexpected{is_folder_error()};
    }
    renew_deletion_date(info_file_of(trashed));
    std::error_code error = exchange(trashed, place);
    if (!error && is_folder(trashed)) {
        error = exchange(trashed, place);
        return std::unexpected{error ? error : is_folder_error()};
    }
    if (!error) {
        return trashed;
    }
    if (missing(error) && !status_of(place)) {
        return back();
    }
    if (!no_exchange(error)) {
        return std::unexpected{error};
    }
    const std::filesystem::path dir = trashed.parent_path().parent_path();
    const TrashDir trash{
        .path = dir, .relative_to = dir == home_ ? std::filesystem::path{} : relative_base(dir)};
    const std::expected<TrashSlot, std::error_code> slot = fill_slot(
        trash, place, [&](const TrashSlot& free) { return rename_new(place, free.item); });
    if (!slot) {
        return std::unexpected{slot.error()};
    }
    if (const auto done = back(); !done) {
        if (!rename_new(slot->item, place)) {
            unlink(slot->info.c_str());
        }
        return done;
    }
    return slot->item;
}

std::expected<std::filesystem::path, std::error_code> ReplacedFiles::trash(
    const std::filesystem::path& place) {
    bool ignored = false;
    const std::expected<TrashDir, std::error_code> trash =
        ready_trash(place.parent_path(), ignored);
    if (!trash) {
        return std::unexpected{trash.error()};
    }
    const std::expected<TrashSlot, std::error_code> slot = fill_slot(
        *trash, place, [&](const TrashSlot& free) { return rename_new(place, free.item); });
    if (!slot) {
        return std::unexpected{slot.error()};
    }
    return slot->item;
}

}  // namespace nordend::fs
