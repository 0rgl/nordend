#include "nordend/fs/directory.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/sort.hpp"

namespace nordend::fs {
namespace {

// Entries between cancellation checks.
constexpr std::size_t kCancelCheckInterval = 64;

EntryKind kind_of(mode_t mode) {
    if (S_ISREG(mode)) {
        return EntryKind::file;
    }
    if (S_ISDIR(mode)) {
        return EntryKind::directory;
    }
    return EntryKind::other;
}

struct DirCloser {
    void operator()(DIR* dir) const noexcept { closedir(dir); }
};

// Only what Entry keeps: a network file system need not fetch the rest. AT_NO_AUTOMOUNT as
// fstatat implies it: listing /mnt mounts nothing.
constexpr unsigned kStatxMask = STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_MTIME;

std::int64_t nanoseconds(const statx_timestamp& time) {
    return (time.tv_sec * 1'000'000'000) + time.tv_nsec;
}

// Fills kind, size and time, each when the file system gave it; false when the entry is gone.
bool stat_entry(int dir_fd, Entry& entry) {
    struct statx info{};
    if (statx(dir_fd, entry.name.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, kStatxMask,
              &info) != 0) {
        return errno != ENOENT;  // keep it with unknown kind on other errors (EACCES, ...)
    }
    if ((info.stx_mask & STATX_TYPE) != 0 && S_ISLNK(info.stx_mode)) {
        entry.is_link = true;
        struct statx target{};
        if (statx(dir_fd, entry.name.c_str(), AT_NO_AUTOMOUNT, kStatxMask, &target) != 0) {
            entry.kind = EntryKind::other;  // dangling
            if ((info.stx_mask & STATX_MTIME) != 0) {
                entry.modified_ns = nanoseconds(info.stx_mtime);
            }
            return true;
        }
        info = target;
    }
    if ((info.stx_mask & STATX_TYPE) != 0) {
        entry.kind = kind_of(info.stx_mode);
    }
    if ((info.stx_mask & STATX_MODE) != 0) {
        entry.mode = static_cast<std::uint16_t>(info.stx_mode & 07777U);
    }
    if ((info.stx_mask & STATX_SIZE) != 0) {
        entry.size = info.stx_size;
    }
    if ((info.stx_mask & STATX_MTIME) != 0) {
        entry.modified_ns = nanoseconds(info.stx_mtime);
    }
    return true;
}

// True when dir_fd is the root of a mounted file system (its device differs from "..", or it is
// "/" where "." and ".." share the same inode). Adapted from noctalia-dev/luciole (MIT).
bool is_mount_root(int dir_fd) {
    struct stat here{};
    struct stat parent{};
    if (fstat(dir_fd, &here) != 0 || fstatat(dir_fd, "..", &parent, 0) != 0) {
        return false;
    }
    return here.st_dev != parent.st_dev ||
           (here.st_dev == parent.st_dev && here.st_ino == parent.st_ino);
}

// A mount root's root-owned lost+found directory is hidden unless dotfiles are shown.
bool is_hidden_lost_found(int dir_fd, bool mount_root, std::string_view name) {
    if (!mount_root || name != "lost+found") {
        return false;
    }
    struct stat info{};
    return fstatat(dir_fd, "lost+found", &info, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) == 0 &&
           S_ISDIR(info.st_mode) && info.st_uid == 0 && info.st_gid == 0;
}

// The type when the kind or the name decides it (no file read), else the name's best guess.
void type_without_content(const MimeDatabase& db, Entry& entry) {
    switch (entry.kind) {
        case EntryKind::directory:
            entry.mime = MimeDatabase::kDirectory;
            return;
        case EntryKind::other:
            entry.mime = entry.is_link ? MimeDatabase::kSymlink : MimeDatabase::kSpecial;
            return;
        case EntryKind::file:
        case EntryKind::unknown:
            break;
    }
    if (entry.size == 0) {
        entry.mime = MimeDatabase::kZeroSize;
        return;
    }
    const MimeDatabase::NameMatch match = db.by_name(entry.name);
    (match.certain ? entry.mime : entry.name_guess) = match.mime;
}

}  // namespace

ReadResult read_directory(const std::filesystem::path& path, const core::CancelToken& token,
                          const ReadOptions& options,
                          const std::function<void(std::vector<Entry> chunk)>& on_chunk) {
    ReadResult result;
    const std::unique_ptr<DIR, DirCloser> dir{opendir(path.c_str())};
    if (!dir) {
        result.error = {errno, std::generic_category()};
        return result;
    }
    const int dir_fd = dirfd(dir.get());
    // Where fstab mounts something and nothing is: the empty folder beneath, never listed. A
    // folder fstab does not name, nor one above, is never judged: autofs maps (/net) list as ever.
    if (const std::optional<FstabMount> missing = missing_mount(options.fstab, path)) {
        result.error = std::make_error_code(std::errc::no_such_device);
        result.problem = core::trf("Nothing is mounted at {}: {} is not mounted",
                                   missing->point.string(), missing->source);
        return result;
    }
    const bool mount_root = is_mount_root(dir_fd);
    const std::string mounts = read_proc_file(options.mount_table);
    result.phone = is_phone_path(mounts, path);
    result.phone_root = result.phone && is_phone_root(mounts, path);
    result.gvfs_share = is_gvfs_share_path(mounts, path);
    result.writable = !result.phone && faccessat(dir_fd, ".", W_OK, AT_EACCESS) == 0;
    std::size_t chunk_size = std::max<std::size_t>(options.first_chunk, 1);
    std::vector<Entry> chunk;
    chunk.reserve(chunk_size);
    std::size_t seen = 0;
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        errno = 0;
        const dirent* item = readdir(dir.get());
        if (item == nullptr) {
            if (errno != 0) {
                result.error = {errno, std::generic_category()};
            }
            break;
        }
        if (seen == 0) {
            result.cut_short = static_cast<bool>(cut_listing(started, path));
        }
        if (++seen % kCancelCheckInterval == 0 && token.cancelled()) {
            return result;
        }
        const std::string_view name{static_cast<const char*>(item->d_name)};
        if (name == "." || name == "..") {
            continue;
        }
        Entry entry{.name = std::string{name}};
        if (!stat_entry(dir_fd, entry)) {
            continue;
        }
        if (is_hidden_lost_found(dir_fd, mount_root, name)) {
            entry.is_hidden = true;
        }
        if (options.mime) {
            type_without_content(*options.mime, entry);
        }
        if (options.sort_keys) {
            entry.sort_key = make_sort_key(entry.name);
        }
        chunk.push_back(std::move(entry));
        if (chunk.size() == chunk_size) {
            if (token.cancelled()) {
                return result;
            }
            result.count += chunk.size();
            on_chunk(std::move(chunk));
            chunk_size = std::min(chunk_size * 2, std::max(options.max_chunk, chunk_size));
            chunk = {};
            chunk.reserve(chunk_size);
        }
    }
    if (!chunk.empty() && !token.cancelled()) {
        result.count += chunk.size();
        on_chunk(std::move(chunk));
    }
    return result;
}

std::vector<std::optional<Entry>> read_entries(const std::filesystem::path& path,
                                               const std::vector<std::string>& names,
                                               const ReadOptions& options) {
    std::vector<std::optional<Entry>> result(names.size());
    const int dir_fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return result;
    }
    const bool mount_root = is_mount_root(dir_fd);
    for (std::size_t i = 0; i < names.size(); ++i) {
        Entry entry{.name = names[i]};
        if (!stat_entry(dir_fd, entry)) {
            continue;  // gone
        }
        if (is_hidden_lost_found(dir_fd, mount_root, entry.name)) {
            entry.is_hidden = true;
        }
        if (options.mime) {
            type_without_content(*options.mime, entry);
        }
        if (options.sort_keys) {
            entry.sort_key = make_sort_key(entry.name);
        }
        result[i] = std::move(entry);
    }
    close(dir_fd);
    return result;
}

Subfolders read_subfolders(const std::filesystem::path& path, const core::CancelToken& token,
                           std::size_t limit) {
    Subfolders result;
    const std::unique_ptr<DIR, DirCloser> dir{opendir(path.c_str())};
    if (!dir) {
        result.error = {errno, std::generic_category()};
        return result;
    }
    const int dir_fd = dirfd(dir.get());
    struct stat self{};
    if (fstat(dir_fd, &self) != 0) {
        result.error = {errno, std::generic_category()};
        return result;
    }
    result.device = self.st_dev;
    result.inode = self.st_ino;
    std::size_t seen = 0;
    for (;;) {
        errno = 0;
        const dirent* item = readdir(dir.get());
        if (item == nullptr) {
            if (errno != 0) {
                result.error = {errno, std::generic_category()};
            }
            break;
        }
        if (++seen % kCancelCheckInterval == 0 && token.cancelled()) {
            return {};
        }
        const std::string_view name{static_cast<const char*>(item->d_name)};
        if (name == "." || name == "..") {
            continue;
        }
        bool folder = item->d_type == DT_DIR;
        if (item->d_type == DT_LNK || item->d_type == DT_UNKNOWN) {
            struct stat info{};
            folder = fstatat(dir_fd, static_cast<const char*>(item->d_name), &info, 0) == 0 &&
                     S_ISDIR(info.st_mode);
        }
        if (folder) {
            result.names.emplace_back(name);
        }
    }
    if (token.cancelled()) {
        return {};
    }
    // One key per name, made before sorting.
    std::vector<std::pair<std::string, std::string>> keyed;
    keyed.reserve(result.names.size());
    for (std::string& name : result.names) {
        keyed.emplace_back(make_sort_key(name), std::move(name));
    }
    std::ranges::sort(keyed);
    for (std::size_t i = 0; i < keyed.size(); ++i) {
        result.names[i] = std::move(keyed[i].second);
    }
    if (result.names.size() > limit) {
        result.more = result.names.size() - limit;
        result.names.resize(limit);
        result.names.shrink_to_fit();
    }
    return result;
}

core::CancelToken load_directory(core::WorkerPool& pool, std::filesystem::path path,
                                 std::function<void(std::vector<Entry> chunk)> on_chunk,
                                 std::function<void(const ReadResult& result)> on_done,
                                 ReadOptions options) {
    return pool.submit_streaming(
        core::Priority::visible,
        [path = std::move(path), options](const core::CancelToken& token, auto& emit) {
            return read_directory(path, token, options,
                                  [&emit](std::vector<Entry> chunk) { emit(std::move(chunk)); });
        },
        [on_chunk = std::move(on_chunk)](std::vector<Entry> chunk) { on_chunk(std::move(chunk)); },
        [on_done = std::move(on_done)](const ReadResult& result) { on_done(result); });
}

}  // namespace nordend::fs
