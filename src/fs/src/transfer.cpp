#include "nordend/fs/transfer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <linux/magic.h>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "cold_chunks.hpp"
#include "dir_pins.hpp"
#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/origin.hpp"
#include "nordend/fs/places.hpp"
#include "replaced.hpp"

namespace nordend::fs {
namespace {

constexpr std::size_t kChunk = kCacheChunk;  // bytes per copy_file_range call
// read/write fallback (between file systems): 128 KiB as cp; 256 KiB and more were 20 % slower
// into a compressed btrfs (benchmarks.md, 0.8.0), the same in tmpfs.
constexpr std::size_t kBuffer = std::size_t{128} << 10U;
constexpr std::string_view kTemporary = ".nordend-part-";  // hidden, recognisable
// Threads copying the files of a folder at once (TransferRequest::threads == 0), and how many
// files may wait for them: the walk stays a little ahead, never the whole tree in memory.
// 8: as fast as 16 with the page cache warm, close to it cold, less CPU (benchmarks.md, 0.8.0).
constexpr std::size_t kCopiers = 8;
constexpr std::size_t kWaiting = 256;

std::error_code last_error() { return {errno, std::generic_category()}; }

// A large file's copy leaves no pages behind, so copying many gigabytes keeps what other programs
// had cached. Each chunk's writeback is started; the chunk before it is waited for and dropped
// (dirty pages cannot be), so the disk never stands still. The source's pages are dropped only
// in the chunks that were not cached before the copy.
class DropBehind {
public:
    DropBehind(int from, int to, std::uint64_t size)
        : from_{from}, to_{to}, cold_{cold_chunks(from, size)} {}

    // After done bytes are copied; false on a write error (errno says which).
    bool advance(off_t done) {
        if (done - started_ < static_cast<off_t>(kChunk)) {
            return true;
        }
        if (!sync(started_, done, SYNC_FILE_RANGE_WRITE) || !drop(dropped_, started_)) {
            return false;
        }
        started_ = done;
        return true;
    }

    // At the end, the rest too.
    bool finish(off_t done) { return drop(dropped_, started_) && drop(started_, done); }

private:
    // False on a write error. A file system without sync_file_range turns dropping off.
    bool sync(off_t begin, off_t end, unsigned flags) {
        if (!on_ || end <= begin) {
            return true;
        }
        if (sync_file_range(to_, begin, end - begin, flags) == 0) {
            return true;
        }
        if (errno == EINVAL || errno == ESPIPE || errno == ENOSYS || errno == EOPNOTSUPP) {
            on_ = false;
            return true;
        }
        return false;
    }

    // [begin, end) of the copy on the disk, then out of the cache (where sync_file_range works),
    // and the source's cold chunks.
    bool drop(off_t begin, off_t end) {
        if (!sync(
                begin, end,
                SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER)) {
            return false;
        }
        if (end <= begin) {
            return true;
        }
        if (on_) {
            posix_fadvise(to_, begin, end - begin, POSIX_FADV_DONTNEED);
        }
        constexpr auto chunk = static_cast<off_t>(kChunk);
        for (auto i = static_cast<std::size_t>(begin / chunk);
             i < cold_.size() && static_cast<off_t>(i) * chunk < end; ++i) {
            if (cold_[i]) {
                const off_t from = std::max(begin, static_cast<off_t>(i) * chunk);
                const off_t to = std::min(end, static_cast<off_t>(i + 1) * chunk);
                posix_fadvise(from_, from, to - from, POSIX_FADV_DONTNEED);
            }
        }
        dropped_ = end;
        return true;
    }

    int from_;
    int to_;
    bool on_{true};
    off_t started_{0};        // writeback started up to here
    off_t dropped_{0};        // dropped up to here
    std::vector<bool> cold_;  // per chunk of the source: not cached before the copy
};

// A file descriptor closed on every path.
class Fd {
public:
    explicit Fd(int fd = -1) : fd_{fd} {}

    ~Fd() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&&) = delete;
    Fd& operator=(Fd&&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }

    // Hands the descriptor over: closing it is the caller's.
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

    // Closes now; the error of close() matters for written files.
    std::error_code close_now() {
        const int fd = std::exchange(fd_, -1);
        return fd >= 0 && close(fd) != 0 ? last_error() : std::error_code{};
    }

private:
    int fd_;
};

// A copy's smaller files reach their disk as the copy goes, not after it. Each one's writeback
// starts once it is copied; before a copier takes the next file, it waits for the oldest while more
// than kUnwritten bytes (the files being copied counted) or kWaitingFiles files wait for the disk.
// The end waits for the rest, and a disk that may be pulled out or keeps its metadata apart (FAT,
// exFAT, NTFS, USB and SD) is synced whole (syncfs), whatever the files' sizes. So a copy is done
// when its disk has it. On a disk writing 10 MB/s, 50 files of 10 MiB were "done" in 28 ms and on
// it 50 s later: a USB stick pulled out meanwhile lost them, and a cancel came too late
// (docs/benchmarks.md). Files of kDropCacheFrom and more pace themselves (DropBehind); a move
// syncs each file before deleting its original. Cancelled, nothing is waited for.
class PacedWriter {
public:
    using Failed = std::function<void(const std::string& where, const std::error_code& code)>;
    using Cancelled = std::function<bool()>;
    using AtWork = std::function<void(bool)>;  // TransferCallbacks::at_work

    // Room for one file's bytes, given back unless the file is added.
    class Room {
    public:
        Room(PacedWriter& writer, std::uint64_t size) : writer_{&writer}, size_{size} {
            writer.reserve(size);
        }

        ~Room() {
            if (writer_ != nullptr) {
                writer_->release(size_);
            }
        }

        Room(const Room&) = delete;
        Room& operator=(const Room&) = delete;
        Room(Room&&) = delete;
        Room& operator=(Room&&) = delete;

    private:
        friend class PacedWriter;
        PacedWriter* writer_;
        std::uint64_t size_;
    };

    // destination: what a disk's error is said of.
    PacedWriter(std::string destination, std::filesystem::path mount_table, Failed failed,
                Cancelled cancelled, AtWork at_work)
        : destination_{std::move(destination)},
          mount_table_{std::move(mount_table)},
          failed_{std::move(failed)},
          cancelled_{std::move(cancelled)},
          at_work_{std::move(at_work)} {}

    PacedWriter(const PacedWriter&) = delete;
    PacedWriter& operator=(const PacedWriter&) = delete;
    PacedWriter(PacedWriter&&) = delete;
    PacedWriter& operator=(PacedWriter&&) = delete;

    ~PacedWriter() {
        for (const Waiting& file : waiting_) {
            close(file.fd);
        }
        for (const Disk& disk : disks_) {
            if (disk.fd >= 0) {
                close(disk.fd);
            }
        }
    }

    // file: a copied file's own descriptor, taken; room: its bytes; where: what its write error is
    // said of.
    void add(Fd& file, Room& room, std::string where) {
        sync_file_range(file.get(), 0, 0, SYNC_FILE_RANGE_WRITE);  // its errors come with the wait
        {
            const std::scoped_lock lock{mutex_};
            waiting_.push_back({.fd = -1, .size = room.size_, .where = std::move(where)});
            waiting_.back().fd = file.release();
            room.writer_ = nullptr;
        }
        changed_.notify_all();
    }

    // The disk of a file copied (any size) into folder: synced whole at the end if it needs it,
    // through the folder (a file held open until then would outlive its temporary name).
    void copied_to(int fd, const std::filesystem::path& folder) {
        struct stat info{};
        if (fstat(fd, &info) != 0) {
            return;
        }
        const auto known = [&] {
            return std::ranges::any_of(
                disks_, [&](const Disk& disk) { return disk.device == info.st_dev; });
        };
        {
            const std::scoped_lock lock{mutex_};
            if (known()) {
                return;
            }
        }
        const bool whole = synced_whole(fd, info.st_dev);
        const int kept = whole ? open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
        if (whole && kept < 0) {
            return;  // no descriptor left: the next file tries again
        }
        const std::scoped_lock lock{mutex_};
        if (known()) {
            if (kept >= 0) {
                close(kept);
            }
            return;
        }
        disks_.push_back({.device = info.st_dev, .fd = kept});
    }

    // Waits for every file still waiting, and for the disks that need it; the copiers are done.
    void finish() {
        std::deque<Waiting> rest;
        {
            const std::scoped_lock lock{mutex_};
            rest.swap(waiting_);
            unwritten_ = 0;
        }
        for (const Waiting& file : rest) {
            if (cancelled_()) {
                close(file.fd);
            } else if (const std::error_code code = written(file)) {
                failed_(file.where, code);
            }
        }
        for (Disk& disk : disks_) {
            if (disk.fd >= 0 && !cancelled_() && syncfs(disk.fd) != 0) {
                failed_(destination_, last_error());
            }
            if (disk.fd >= 0) {
                close(std::exchange(disk.fd, -1));
            }
        }
    }

private:
    static constexpr std::uint64_t kUnwritten = std::uint64_t{64} << 20U;
    static constexpr std::uint64_t kInFlight = 2 * kUnwritten;
    static constexpr std::size_t kWaitingFiles = 64;  // descriptors held open, of RLIMIT_NOFILE
    static constexpr int kDeepest = 4;

    struct Waiting {
        int fd;
        std::uint64_t size;
        std::string where;
    };

    struct Disk {
        dev_t device;
        int fd;  // -1: not synced whole
    };

    // Files being copied count too, up to kInFlight: past it a copier waits for one of them to be
    // added (or given up), never for one being written, so the next file is read while the last
    // is written.
    void reserve(std::uint64_t size) {
        if (cancelled_()) {
            const std::scoped_lock lock{mutex_};
            unwritten_ += size;
            return;
        }
        std::unique_lock lock{mutex_};
        for (;;) {
            if (!waiting_.empty() &&
                (unwritten_ + size > kUnwritten || waiting_.size() >= kWaitingFiles)) {
                const Waiting oldest = std::move(waiting_.front());
                waiting_.pop_front();
                lock.unlock();
                const std::error_code code = written(oldest);
                lock.lock();
                unwritten_ -= oldest.size;
                changed_.notify_all();
                if (code) {
                    lock.unlock();
                    failed_(oldest.where, code);
                    lock.lock();
                }
            } else if (waiting_.empty() && unwritten_ > 0 && unwritten_ + size > kInFlight) {
                if (at_work_) {
                    at_work_(false);  // paused copiers may hold the room
                }
                changed_.wait(lock);
                if (at_work_) {
                    at_work_(true);
                }
            } else {
                break;
            }
            lock.unlock();
            const bool stop = cancelled_();
            lock.lock();
            if (stop) {
                break;
            }
        }
        unwritten_ += size;
    }

    void release(std::uint64_t size) {
        {
            const std::scoped_lock lock{mutex_};
            unwritten_ -= size;
        }
        changed_.notify_all();
    }

    // On its disk, then out of the cache, then closed. sync_file_range sends nothing to a server:
    // a network or FUSE file system syncs the file instead, and its close() may give the error.
    // A write error is told once per open file, so fdatasync is only for a file system without
    // sync_file_range: after an EIO it would say nothing.
    static std::error_code written(const Waiting& file) {
        int done = -1;
        if (remote(file.fd)) {
            done = fdatasync(file.fd);
        } else {
            done = sync_file_range(
                file.fd, 0, 0,
                SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
            if (done != 0 &&
                (errno == EINVAL || errno == ESPIPE || errno == ENOSYS || errno == EOPNOTSUPP)) {
                done = fdatasync(file.fd);
            }
        }
        std::error_code code = done == 0 ? std::error_code{} : last_error();
        if (!code) {
            posix_fadvise(file.fd, 0, 0, POSIX_FADV_DONTNEED);
        }
        if (close(file.fd) != 0 && !code) {
            code = last_error();
        }
        return code;
    }

    static bool remote(int fd) {
        struct statfs disk{};
        if (fstatfs(fd, &disk) != 0) {
            return true;
        }
        switch (static_cast<unsigned long>(disk.f_type)) {  // NOLINT(google-runtime-int)
            case NFS_SUPER_MAGIC:
            case SMB_SUPER_MAGIC:
            case CIFS_SUPER_MAGIC:
            case SMB2_SUPER_MAGIC:
            case FUSE_SUPER_MAGIC:
            case CEPH_SUPER_MAGIC:
            case V9FS_MAGIC:
            case AFS_SUPER_MAGIC:
            case AFS_FS_MAGIC:
                return true;
            default:
                return false;
        }
    }

    // FAT, exFAT, NTFS (fuseblk too) and removable disks can be unplugged early, so they are synced
    // whole. Other disks are not: syncfs would wait for every program's writes.
    [[nodiscard]] bool synced_whole(int fd, dev_t device) const {
        struct statfs disk{};
        if (fstatfs(fd, &disk) == 0) {
            const auto magic = static_cast<std::uint64_t>(disk.f_type);
            const std::string mount_type = magic == FUSE_SUPER_MAGIC
                                               ? mount_type_of(read_proc_file(mount_table_), device)
                                               : std::string{};
            if (synced_whole_type(magic, mount_type)) {
                return true;
            }
        }
        return removable(device, 0);
    }

    // A USB disk, an SD card (an eMMC soldered in is not) or a disk sysfs calls removable, through
    // what it is made of: LUKS, LVM and md (slaves), a loop file, or for btrfs, whose files have a
    // device number of their own, the device mountinfo names.
    // NOLINTNEXTLINE(misc-no-recursion): at most kDeepest layers
    static bool removable(dev_t device, int depth) {
        if (depth > kDeepest) {
            return false;
        }
        std::error_code error;
        std::filesystem::path block = std::filesystem::canonical(
            std::format("/sys/dev/block/{}:{}", major(device), minor(device)), error);
        if (error) {
            struct stat source{};
            const std::string name = mount_source(device);
            return name.starts_with("/dev/") && stat(name.c_str(), &source) == 0 &&
                   S_ISBLK(source.st_mode) && source.st_rdev != device &&
                   removable(source.st_rdev, depth + 1);
        }
        if (block.string().find("/usb") != std::string::npos) {
            return true;
        }
        if (std::filesystem::exists(block / "partition", error)) {
            block = block.parent_path();
        }
        if (block.string().find("/mmc") != std::string::npos) {
            return first_line(block / "device" / "type") == "SD";
        }
        if (first_line(block / "removable") == "1") {
            return true;
        }
        for (std::filesystem::directory_iterator slave{block / "slaves", error};
             slave != std::filesystem::directory_iterator{}; slave.increment(error)) {
            const std::string text = first_line(slave->path() / "dev");
            const char* const end = text.data() + text.size();
            unsigned major_number = 0;
            unsigned minor_number = 0;
            const auto [colon, bad_major] = std::from_chars(text.data(), end, major_number);
            if (bad_major == std::errc{} && colon != end && *colon == ':' &&
                std::from_chars(colon + 1, end, minor_number).ec == std::errc{} &&
                removable(makedev(major_number, minor_number), depth + 1)) {
                return true;
            }
        }
        struct stat backing{};
        const std::string file = first_line(block / "loop" / "backing_file");
        return !file.empty() && stat(file.c_str(), &backing) == 0 &&
               removable(backing.st_dev, depth + 1);
    }

    static std::string first_line(const std::filesystem::path& file) {
        std::ifstream in{file};
        std::string line;
        std::getline(in, line);
        return line;
    }

    // What mountinfo says is mounted as device: "/dev/sdb1" for a btrfs on it.
    static std::string mount_source(dev_t device) {
        std::ifstream in{"/proc/self/mountinfo"};
        const std::string wanted = std::format(" {}:{} ", major(device), minor(device));
        for (std::string line; std::getline(in, line);) {
            const std::size_t at = line.find(wanted);
            const std::size_t dash = line.find(" - ");
            if (at == std::string::npos || dash == std::string::npos || at > dash) {
                continue;
            }
            std::istringstream fields{line.substr(dash + 3)};
            std::string type;
            std::string source;
            fields >> type >> source;
            return source;
        }
        return {};
    }

    std::string destination_;
    std::filesystem::path mount_table_;
    Failed failed_;
    Cancelled cancelled_;
    AtWork at_work_;
    std::mutex mutex_;
    std::condition_variable changed_;  // a file added, written or not coming
    std::deque<Waiting> waiting_;
    std::uint64_t unwritten_{0};
    std::vector<Disk> disks_;
};

std::optional<struct stat> status_of(const std::filesystem::path& path) {
    struct stat info{};
    if (lstat(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return info;
}

// Queries the server rather than a network mount's attribute cache so a file modified elsewhere
// while being copied is not deleted.
std::optional<struct stat> fresh_status_of(int dir_fd, const char* path) {
    struct statx raw{};
    if (statx(dir_fd, path, AT_SYMLINK_NOFOLLOW | AT_STATX_FORCE_SYNC, STATX_BASIC_STATS, &raw) !=
        0) {
        return std::nullopt;
    }
    struct stat info{};
    info.st_dev = makedev(raw.stx_dev_major, raw.stx_dev_minor);
    info.st_ino = static_cast<ino_t>(raw.stx_ino);
    info.st_mode = raw.stx_mode;
    info.st_nlink = raw.stx_nlink;
    info.st_size = static_cast<off_t>(raw.stx_size);
    info.st_mtim = {.tv_sec = static_cast<time_t>(raw.stx_mtime.tv_sec),
                    .tv_nsec = static_cast<decltype(timespec::tv_nsec)>(raw.stx_mtime.tv_nsec)};
    info.st_ctim = {.tv_sec = static_cast<time_t>(raw.stx_ctime.tv_sec),
                    .tv_nsec = static_cast<decltype(timespec::tv_nsec)>(raw.stx_ctime.tv_nsec)};
    return info;
}

constexpr std::string_view kOpenFolders = "/proc/self/fd/";  // Engine::open_folder()

bool taken(const std::filesystem::path& path) { return status_of(path).has_value(); }

// The folders a transfer goes from and to are followed, as Extract follows its folder (a
// ~/Pictures that is a link to another disk). What is copied from them or made in them never is.
std::optional<struct stat> folder_status_of(const std::filesystem::path& path) {
    struct stat info{};
    if (stat(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return info;
}

bool same_inode(const struct stat& one, const struct stat& other) {
    return one.st_dev == other.st_dev && one.st_ino == other.st_ino;
}

// A share mounted twice may have two device numbers: the same dates to the nanosecond will do.
// An unchanged file in a btrfs snapshot looks the same too, so only a move may ask.
bool maybe_same(const struct stat& one, const struct stat& other) {
    const auto equal = [](const timespec& a, const timespec& b) {
        return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
    };
    return same_inode(one, other) ||
           (one.st_ino == other.st_ino && one.st_size == other.st_size &&
            equal(one.st_ctim, other.st_ctim) && equal(one.st_mtim, other.st_mtim));
}

// rename(2) that never replaces (with a check first where the file system lacks it).
std::error_code rename_new(const std::filesystem::path& from, const std::filesystem::path& to) {
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    if (taken(to)) {
        return std::make_error_code(std::errc::file_exists);
    }
    return std::rename(from.c_str(), to.c_str()) == 0 ? std::error_code{} : last_error();
}

// A finished copy's temporary (part) renamed to target, never replacing it. Where the file system
// has no RENAME_NOREPLACE (NFS, NTFS-3G, FUSE), a hard link takes the name, failing when it is
// taken; only without hard links is the name checked first. open: a descriptor still on part,
// closed before its name goes (NFS and FUSE would keep an open file as .nfsXXXX or
// .fuse_hiddenXXXX).
std::error_code publish(const std::filesystem::path& part, const std::filesystem::path& target,
                        Fd* open = nullptr) {
    if (renameat2(AT_FDCWD, part.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    if (open != nullptr) {
        if (const std::error_code closed = open->close_now()) {
            return closed;
        }
    }
    if (linkat(AT_FDCWD, part.c_str(), AT_FDCWD, target.c_str(), 0) == 0) {
        unlink(part.c_str());  // the copy is in place: a temporary left is only its second name
        return {};
    }
    if (errno != EPERM && errno != EOPNOTSUPP && errno != ENOSYS && errno != EMLINK) {
        return last_error();
    }
    return rename_new(part, target);
}

std::error_code rename_over(const std::filesystem::path& from, const std::filesystem::path& to) {
    return std::rename(from.c_str(), to.c_str()) == 0 ? std::error_code{} : last_error();
}

void sync_directory(const std::filesystem::path& directory) {
    const Fd fd{open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (fd.get() >= 0) {
        fsync(fd.get());
    }
}

// "P1.ORF" -> "P1 2.ORF", "x.tar.gz" -> "x 2.tar.gz"; a folder or a name without extension:
// "Trip 2".
std::string numbered(const std::string& name, bool folder, int number) {
    const std::size_t start = folder ? name.size() : extension_start(name);
    return std::format("{} {}{}", name.substr(0, start), number, name.substr(start));
}

bool is_share_mount(std::string_view mount_type) noexcept {
    constexpr std::array<std::string_view, 5> types{"nfs", "nfs4", "cifs", "smb3", "fuse.sshfs"};
    return std::ranges::contains(types, mount_type);
}

std::error_code rename_new_at(int dir, const char* from, const char* to) {
    if (renameat2(dir, from, dir, to, RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    struct stat existing{};
    if (fstatat(dir, to, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        return std::make_error_code(std::errc::file_exists);
    }
    if (errno != ENOENT) {
        return last_error();
    }
    return renameat(dir, from, dir, to) == 0 ? std::error_code{} : last_error();
}

bool same_aside(const struct stat& seen, const struct stat& now) noexcept {
    return now.st_dev == seen.st_dev && now.st_ino == seen.st_ino &&
           (now.st_mode & S_IFMT) == (seen.st_mode & S_IFMT) && now.st_size == seen.st_size &&
           now.st_mtim.tv_sec == seen.st_mtim.tv_sec && now.st_mtim.tv_nsec == seen.st_mtim.tv_nsec;
}

bool rename_rejected(const std::error_code& code) noexcept {
    return code == std::errc::permission_denied || code == std::errc::operation_not_permitted ||
           code == std::errc::invalid_argument || code == std::errc::operation_not_supported ||
           code == std::errc::function_not_supported;
}

std::string stranded_error(std::string_view problem, std::string_view hidden,
                           std::string_view name) {
    return core::trf("{}; {}", problem,
                     core::trf("“{}” could not be named “{}” again", hidden, name));
}

std::string remove_aside(int dir, const std::string& name, const struct stat& seen) {
    std::random_device random;
    std::string hidden;
    std::error_code failed;
    for (int attempt = 0; attempt < 16; ++attempt) {
        hidden = hidden_name(random);
        failed = rename_new_at(dir, name.c_str(), hidden.c_str());
        if (!failed) {
            return finish_aside(dir, name, hidden, seen);
        }
        if (failed != std::errc::file_exists) {
            break;
        }
    }
    if (failed == std::errc::file_exists) {
        return failed.message();
    }
    // The server may have performed the rename and lost the reply.
    if (fresh_status_of(dir, hidden.c_str())) {
        return finish_aside(dir, name, hidden, seen);
    }
    const std::error_code probe = last_error();
    bool unlink_direct = rename_rejected(failed);
    if (failed == std::errc::no_such_file_or_directory) {
        if (probe != std::errc::no_such_file_or_directory) {
            return probe.message();
        }
        unlink_direct = true;
    }
    if (unlink_direct) {
        const std::optional<struct stat> now = fresh_status_of(dir, name.c_str());
        if (!now) {
            return errno == ENOENT ? std::string{} : last_error().message();
        }
        if (!same_aside(seen, *now)) {
            return core::tr("changed while being copied");
        }
        return unlinkat(dir, name.c_str(), 0) == 0 || errno == ENOENT ? std::string{}
                                                                      : last_error().message();
    }
    return probe == std::errc::no_such_file_or_directory
               ? failed.message()
               : stranded_error(failed.message(), hidden, name);
}

// Numbers free for a photo but not for its sidecars, before those are numbered on their own.
constexpr int kMostTogether = 100;

}  // namespace

bool windows_names(std::string_view mount_type) {
    constexpr std::array<std::string_view, 6> types{"vfat", "msdos", "exfat",
                                                    "ntfs", "ntfs3", "fuseblk"};
    return std::ranges::contains(types, mount_type);
}

std::string fitting(std::string name) {
    for (char& c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view{R"(\:*?"<>|)"}.contains(c)) {
            c = '_';
        }
    }
    if (name.ends_with('.') || name.ends_with(' ')) {
        name.back() = '_';
    }
    return name;
}

NewNames fitting_names(std::vector<std::string> names, std::vector<std::string> others,
                       const std::function<bool(const std::string& name)>& is_folder) {
    NewNames changed;
    const auto tidy = [](std::vector<std::string>& list) {
        std::ranges::sort(list);
        list.erase(std::ranges::unique(list).begin(), list.end());
    };
    tidy(names);
    tidy(others);
    std::unordered_set<std::string> used;  // folded: case does not count there
    if (std::ranges::all_of(names, [&](const std::string& name) {
            return fitting(name) == name && used.insert(folded(name)).second;
        })) {
        return changed;
    }
    used.clear();
    std::vector<std::string> all;
    all.reserve(names.size() + others.size());
    std::ranges::set_union(names, others, std::back_inserter(all));
    std::unordered_set<std::string> has_sidecar;  // the photos the used sidecars belong to
    const auto use = [&](const std::string& name) {
        used.insert(folded(name));
        for (std::string& photo : photos_of(name)) {
            has_sidecar.insert(std::move(photo));
        }
    };
    // The names that stay: of those that differ only in case the first, and names before others.
    // A photo and its sidecars stay together or not at all.
    const SidecarIndex index{all};
    std::unordered_set<std::string> settled;
    std::unordered_set<std::string> following;  // the sidecars of photos that change
    const auto settle = [&](const std::string& name) {
        std::vector<std::string> unit = index.of(name);
        std::erase_if(unit, [&](const std::string& sidecar) { return settled.contains(sidecar); });
        unit.push_back(name);
        if (std::ranges::all_of(unit, [&](const std::string& each) {
                return fitting(each) == each && !used.contains(folded(each));
            })) {
            std::ranges::for_each(unit, use);
            settled.insert(unit.begin(), unit.end());
        } else {
            unit.pop_back();
            following.insert(unit.begin(), unit.end());
        }
    };
    for (const std::vector<std::string>* const list : {&names, &others}) {
        for (const bool sidecars : {false, true}) {  // photos first
            for (const std::string& name : *list) {
                if (name.ends_with(".xmp") == sidecars && !settled.contains(name) &&
                    !following.contains(name)) {
                    settle(name);
                }
            }
        }
    }
    const auto free = [&](const std::string& name) {
        const std::string key = folded(name);
        return !used.contains(key) && !has_sidecar.contains(key) &&
               std::ranges::none_of(photos_of(name),
                                    [&](const std::string& photo) { return used.contains(photo); });
    };
    // Where the numbers of each name wanted go on: thousands may want one.
    std::unordered_map<std::string, int> next;
    const auto rename = [&](const std::string& name) {
        const std::string wanted = fitting(name);
        std::vector<std::string> sidecars = index.of(name);
        std::string as = wanted;
        const auto fits = [&] {
            return free(as) && std::ranges::all_of(sidecars, [&](const std::string& sidecar) {
                       return free(sidecar_name(sidecar, name, as));
                   });
        };
        if (!fits()) {
            const bool folder = is_folder(name);
            int& number = next.try_emplace(folded(wanted) + (folder ? "/" : ""), 2).first->second;
            as = numbered(wanted, folder, number);
            for (int apart = 0; !fits();) {
                if (free(as) && ++apart == kMostTogether) {
                    sidecars.clear();
                } else {
                    as = numbered(wanted, folder, ++number);
                }
            }
        }
        for (const std::string& sidecar : sidecars) {
            std::string follows = sidecar_name(sidecar, name, as);
            use(follows);
            changed.insert_or_assign(sidecar, std::move(follows));
        }
        use(as);
        changed.insert_or_assign(name, std::move(as));
    };
    for (const bool sidecars : {false, true}) {  // photos first
        for (const std::string& name : all) {
            if (name.ends_with(".xmp") == sidecars && !settled.contains(name) &&
                !changed.contains(name)) {
                rename(name);
            }
        }
    }
    return changed;
}

namespace {

bool is_folder_at(const std::filesystem::path& path) {
    const std::optional<struct stat> info = status_of(path);
    return info && S_ISDIR(info->st_mode);
}

std::filesystem::path normalize_path(std::filesystem::path path) {
    path = path.lexically_normal();
    return !path.has_filename() && path != path.root_path() ? path.parent_path() : path;
}

bool retryable_open(const std::error_code& code) noexcept {
    return code != std::errc::too_many_symbolic_link_levels && code != std::errc::not_a_directory &&
           code != std::errc::cross_device_link;
}

// One top-level item and the sidecars that travel with it.
struct Group {
    std::string name;
    struct stat info{};
    std::vector<std::string> sidecars;
    std::string folder{};  // NOLINT(readability-redundant-member-init): ItemsIn::folder
    bool here{false};      // it is in the destination already
    // An undo's: sidecars whose new file is gone.
    std::vector<const KeptFile*> left{};  // NOLINT(readability-redundant-member-init)

    [[nodiscard]] std::filesystem::path in(const std::filesystem::path& source) const {
        return folder.empty() ? source : source / folder;
    }

    [[nodiscard]] std::string label(const std::string& item, const std::string& where) const {
        const std::string& parent = folder.empty() ? where : folder;
        return parent.empty() ? item : std::format("{}/{}", parent, item);
    }
};

// What became of a group: placed under name (none: skipped, failed or cancelled).
struct Outcome {
    std::optional<std::string> name;
    bool replaced{false};          // it took the place of a file: not among the items
    bool merged{false};            // a folder merged into the one there
    std::vector<PlacedItem> made;  // merged: what it put there that was not there
};

// A moved file as it was copied: removed from the source only while still the same.
struct Arrived {
    Arrived(std::string entry, const struct stat& info)
        : name{std::move(entry)},
          size{info.st_size},
          modified{info.st_mtim},
          changed{info.st_ctim},
          linked{info.st_nlink > 1} {}

    std::string name;
    off_t size;
    timespec modified;
    timespec changed;
    bool linked;

    // Links to one file: removing one changes the date of the others.
    [[nodiscard]] bool same(const struct stat& now) const {
        const auto equal = [](const timespec& one, const timespec& other) {
            return one.tv_sec == other.tv_sec && one.tv_nsec == other.tv_nsec;
        };
        return now.st_size == size && equal(now.st_mtim, modified) &&
               (linked || equal(now.st_ctim, changed));
    }
};

// A folder being copied: finished (permissions, dates) only once every file in it has been
// copied, bottom-up.
struct Building {
    std::filesystem::path source;
    std::filesystem::path made;  // its hidden name, or its own inside another being built
    std::filesystem::path to;    // final destination path once renamed
    struct stat info{};
    std::string where;
    Building* parent{nullptr};
    bool copies_only{false};
    bool failed{false};              // something in it did not arrive (Engine::state_)
    std::vector<Arrived> arrived{};  // a move's files and links to remove (Engine::state_)
};

// Work for the copiers: a file inside a folder being built, or a loose file and its sidecars.
struct Job {
    std::function<bool()> work;  // false: it did not arrive (the error is already written)
    Building* folder{nullptr};   // marked incomplete then
};

class Engine {
public:
    Engine(const TransferRequest& request, const core::CancelToken& token,
           const TransferCallbacks& callbacks)
        : request_{request},
          token_{token},
          callbacks_{callbacks},
          files_{request.trash, request.trash_top, request.mount_table},
          gone_{request.fstab},
          strangers_{strangers_of(request)},
          threads_{request.threads == 0 ? kCopiers : request.threads} {}

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    ~Engine() { stop_copiers(); }

    TransferResult run();

private:
    TransferResult finished() {
        stop_copiers();
        paced_.finish();
        result_.cancelled = cancelled_;
        if (cancelled_ || !result_.refused.empty() || failed_overflow_) {
            result_.failed.clear();
        } else if (!result_.failed.empty()) {
            // Path comparison is component-wise, so a folder's entries follow right after it.
            std::ranges::stable_sort(result_.failed, {}, &PlacedItem::from);
            std::vector<PlacedItem> kept;
            kept.reserve(result_.failed.size());
            for (PlacedItem& item : result_.failed) {
                if (token_.cancelled()) {
                    kept.clear();
                    break;
                }
                const bool covered =
                    !kept.empty() && std::ranges::mismatch(kept.back().from, item.from).in1 ==
                                         kept.back().from.end();
                if (!covered && !gone_(item.from)) {
                    kept.push_back(std::move(item));
                }
            }
            result_.failed = std::move(kept);
        }
        return std::move(result_);
    }

    // Any thread.
    [[nodiscard]] bool cancelled() {
        if (callbacks_.wait_if_paused) {
            callbacks_.wait_if_paused();
        }
        if (token_.cancelled()) {
            cancelled_ = true;
        }
        return cancelled_;
    }

    // Progress and errors come from the walk and from the copiers: one at a time, and so are the
    // callbacks (TransferQueue's throttle is not thread-safe).
    void report() {
        const std::scoped_lock lock{state_};
        report_locked();
    }

    void report_locked() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    void add_bytes(std::uint64_t bytes) {
        const std::scoped_lock lock{state_};
        progress_.bytes_done += bytes;
        result_.bytes_done += bytes;
        report_locked();
    }

    void add_file() {
        const std::scoped_lock lock{state_};
        ++progress_.files_done;
        ++result_.files_done;
        report_locked();
    }

    void begin_upload() {
        const std::scoped_lock lock{state_};
        ++active_uploads_;
        if (active_uploads_ == 1) {
            progress_.uploading = true;
            report_locked();
        }
    }

    void end_upload() {
        const std::scoped_lock lock{state_};
        if (active_uploads_ > 0) {
            --active_uploads_;
            if (active_uploads_ == 0) {
                progress_.uploading = false;
                report_locked();
            }
        }
    }

    // A move's source is no longer as info has it, and the error is written. One that is gone
    // has not changed: the copy is all there is of it.
    bool changed(const std::filesystem::path& source, const struct stat& info,
                 const std::string& where, std::optional<struct stat>* seen = nullptr) {
        const std::optional<struct stat> now = fresh_status_of(AT_FDCWD, source.c_str());
        if (!now) {
            const std::error_code why = last_error();
            if (why == std::errc::no_such_file_or_directory) {
                if (seen != nullptr) {
                    seen->reset();
                }
                return false;
            }
            error(where, why);
            return true;
        }
        if (same_inode(*now, info) && Arrived{{}, info}.same(*now)) {
            if (seen != nullptr) {
                *seen = *now;
            }
            return false;
        }
        error(where, core::tr("changed while being copied"));
        return true;
    }

    // TransferResult::settled.
    void settle(const std::filesystem::path& key) {
        if (request_.undo) {
            const std::scoped_lock lock{state_};
            result_.settled.push_back(key);
        }
    }

    // A photo that stays for good, with its sidecars.
    void settle_all(const std::filesystem::path& source, const Group& group) {
        const auto key = [&](const std::string& name) {
            const KeptFile* const file = given(source / name);
            return file == nullptr ? source / name : file->key();
        };
        settle(key(group.name));
        for (const std::string& sidecar : group.sidecars) {
            settle(key(sidecar));
        }
        for (const KeptFile* const file : group.left) {
            settle(file->key());
        }
    }

    // The original of a loose file or link that arrived: a newer one stays.
    void remove_original(const std::filesystem::path& source, const struct stat& info,
                         const std::filesystem::path& target, const std::string& where,
                         const KeptFile* undone) {
        sync_directory(target.parent_path());
        std::optional<struct stat> seen;
        if (changed(source, info, where, &seen)) {
            return;
        }
        if (undone != nullptr) {
            bring_back(*undone, where, true);
        } else if (!seen) {
            return;  // already gone: not an error
        } else if (on_share(info.st_dev)) {
            const std::filesystem::path parent = source.parent_path();
            const Fd dir{parent.empty() ? -1
                                        : open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
            if (!parent.empty() && dir.get() < 0) {
                if (errno != ENOENT) {
                    error(where, last_error());
                }
                return;
            }
            const int at = parent.empty() ? AT_FDCWD : dir.get();
            if (const std::string problem = remove_aside(at, source.filename().string(), *seen);
                !problem.empty()) {
                error(where, problem);
            }
        } else if (unlink(source.c_str()) != 0 && errno != ENOENT) {
            error(where, last_error());
        }
    }

    // The replaced file takes its place back, over the new one, which has arrived where it goes, or
    // (over false) only when the place is free. Looked at again, as copying may have taken long.
    bool bring_back(const KeptFile& undone, const std::string& where, bool over) {
        const InTrash found = find_replaced(undone);
        if (found == InTrash::here) {
            const std::error_code failed = take_back(undone, undone.to, over);
            if (failed) {
                error(where, failed);
            } else {
                settle(undone.key());
            }
            return !failed;
        }
        if (found == InTrash::no_disk) {
            const std::scoped_lock lock{state_};
            result_.errors.push_back(no_disk_text(undone));
            return false;
        }
        settle(undone.key());
        const std::scoped_lock lock{state_};
        ++result_.gone;
        return false;
    }

    // An undone move's photo whose new file is gone, or a sidecar: the old ones only.
    void bring_back_alone(std::span<const KeptFile* const> files) {
        std::optional<std::filesystem::path> back;
        for (const KeptFile* const file : files) {
            if (bring_back(*file, file->to.filename().string(), false) && !back) {
                back = file->to;
            }
        }
        if (back) {
            const std::scoped_lock lock{state_};
            result_.brought_back.push_back(std::move(*back));
        }
    }

    // part or a moved file takes the place of the file at target, which goes to the trash where
    // its disk has one.
    std::error_code replace_file(const std::filesystem::path& from,
                                 const std::filesystem::path& target) {
        if (!files_.keeps(target.parent_path())) {
            return rename_over(from, target);
        }
        std::expected<KeptFile, std::error_code> put = files_.put(from, target);
        if (!put) {
            return put.error();
        }
        const std::scoped_lock lock{state_};
        put_.insert_or_assign(target.native(), std::move(*put));
        return {};
    }

    // place() for a loose file or a sidecar of it: with what it replaced, or nullopt. An undo's
    // brings the file it had replaced back to source (KeptFile::there then).
    std::optional<KeptFile> place_file(const std::filesystem::path& source,
                                       const std::filesystem::path& target,
                                       const std::string& where, bool replace, bool onto_device,
                                       bool* recorded = nullptr);

    // The sidecars of name, a file in source, that go with it.
    [[nodiscard]] std::vector<std::string> going_along(const SidecarIndex& sidecars,
                                                       const std::filesystem::path& source,
                                                       const std::string& name) const {
        std::vector<std::string> along = sidecars.of(name);
        std::erase_if(along, [&](const std::string& sidecar) {
            return strangers_.contains((source / sidecar).native());
        });
        return along;
    }

    // The entry of request_.kept for the file at source; null when there is none.
    [[nodiscard]] const KeptFile* given(const std::filesystem::path& source) const {
        const auto it = given_.find(source.native());
        return it == given_.end() ? nullptr : it->second;
    }

    // A copier may ask too.
    bool copies_only(dev_t device) {
        const std::scoped_lock lock{devices_};
        const auto [it, added] = copies_only_.try_emplace(device, false);
        if (added) {
            it->second = takes_copies_only(mount_type_of(mounts_, device));
        }
        return it->second;
    }

    bool on_gvfs(dev_t device) {
        if (!has_gvfs_) {
            return false;
        }
        const std::scoped_lock lock{devices_};
        const auto [it, added] = on_gvfs_.try_emplace(device, false);
        if (added) {
            it->second = mount_type_of(mounts_, device) == "fuse.gvfsd-fuse";
        }
        return it->second;
    }

    bool on_share(dev_t device) {
        if (!has_share_) {
            return false;
        }
        const std::scoped_lock lock{devices_};
        const auto [it, added] = on_share_.try_emplace(device, false);
        if (added) {
            it->second = is_share_mount(mount_type_of(mounts_, device));
        }
        return it->second;
    }

    static std::string copy_instead(const std::filesystem::path& folder) {
        return core::trf("Cannot move to or from {}, a phone or network folder: copy instead",
                         folder.string());
    }

    void add_renamed() {
        const std::scoped_lock lock{state_};
        ++result_.renamed;
    }

    // Inside a folder being built: name became target's.
    void add_renamed(const std::filesystem::path& target, const std::string& name) {
        const std::scoped_lock lock{state_};
        ++result_.renamed;
        if (!moving_) {
            return;
        }
        if (result_.changed_names.size() < request_.most_changed_names) {
            result_.changed_names.push_back({.path = target.string(), .name = name});
        } else {
            ++result_.changed_names_lost;
        }
    }

    void error(const std::string& where, const std::error_code& code) {
        const std::scoped_lock lock{state_};
        result_.errors.push_back(std::format("{}: {}", where, code.message()));
    }

    void error(const std::string& where, std::string_view what) {
        const std::scoped_lock lock{state_};
        result_.errors.push_back(std::format("{}: {}", where, what));
    }

    void warn(const std::string& where, std::string_view what) {
        const std::scoped_lock lock{state_};
        result_.warnings.push_back(std::format("{}: {}", where, what));
    }

    void record_failed(std::string_view where, const std::filesystem::path& to) {
        if (!track_failed_ || cancelled_) {
            return;
        }
        const std::scoped_lock lock{state_};
        if (failed_overflow_) {
            return;
        }
        if (result_.failed.size() >= request_.most_failed) {
            result_.failed.clear();
            failed_overflow_ = true;
        } else {
            result_.failed.push_back({.from = request_.source / where, .to = to});
        }
    }

    // Opens a source folder before mkdir so an unreadable folder leaves no empty target behind.
    std::optional<std::filesystem::directory_iterator> open_dir(const std::filesystem::path& source,
                                                                const std::string& where,
                                                                const std::filesystem::path& target,
                                                                std::error_code& cut) {
        const auto started = std::chrono::steady_clock::now();
        std::error_code listed;
        std::filesystem::directory_iterator it{source, listed};
        if (listed) {
            error(where, listed);
            record_failed(where, target);
            return std::nullopt;
        }
        cut = cut_listing(started, source);
        return it;
    }

    void prune_empty_sources(std::vector<std::string> placed_folders);

    // On an rclone mount nothing under an item's name is deleted: what arrived stays, said so.
    void incomplete(const std::string& where, const std::filesystem::path& target) {
        error(where, core::trf("incomplete, left on the rclone mount at {}", target.string()));
    }

    void fail(Building* folder) {
        if (folder != nullptr) {
            const std::scoped_lock lock{state_};
            folder->failed = true;
        }
    }

    void arrived(Building& folder, const std::string& name, const struct stat& info) {
        if (moving_) {
            const std::scoped_lock lock{state_};
            folder.arrived.emplace_back(name, info);
        }
    }

    // The copiers: started at the first file handed over, stopped by the destructor.
    void hand_over(Job job);
    void wait_for_copiers();  // until every file handed over is done
    // Asks once the files handed over have been taken, so that at_work() counts them.
    Resolution ask(const Conflict& conflict);
    template <class Ready>
    void wait_for_room(std::unique_lock<std::mutex>& lock, Ready ready);

    void at_work(bool on) const {
        if (callbacks_.at_work) {
            callbacks_.at_work(on);
        }
    }

    void copier();
    void stop_copiers();
    // Inside the folder an outermost copy is building, once its files are done: each folder
    // finished, the deepest first.
    bool finish(std::deque<Building>& folders);
    // Removes what arrived from the folders moved.
    void remove_moved(std::deque<Building>& folders);

    struct AroundGuard {
        std::vector<struct stat>& list;
        std::size_t size;

        AroundGuard(std::vector<struct stat>& target, const struct stat* extra)
            : list{target}, size{target.size()} {
            if (extra != nullptr) {
                list.push_back(*extra);
            }
        }

        ~AroundGuard() { list.resize(size); }

        AroundGuard(const AroundGuard&) = delete;
        AroundGuard& operator=(const AroundGuard&) = delete;
        AroundGuard(AroundGuard&&) = delete;
        AroundGuard& operator=(AroundGuard&&) = delete;
    };

    void count(const std::filesystem::path& path);
    void count_in(const std::filesystem::path& path, std::vector<struct stat>& active);

    [[nodiscard]] bool is_around(const struct stat& info) const {
        return std::ranges::any_of(around_, [&](const struct stat& other) {
            return moving_ ? maybe_same(info, other) : same_inode(info, other);
        });
    }

    // Moves or copies one item to target; where names it in messages. false when it failed or
    // was cancelled (the source then stays). fresh: target's folder is one this transfer is
    // building under a hidden name, so nobody sees target before that folder is renamed, and a
    // cancelled copy removes it whole: items are written under their own names, no temporary.
    bool place(const std::filesystem::path& source, const std::filesystem::path& target,
               const std::string& where, bool replace, bool fresh = false, bool onto_device = false,
               const KeptFile* undone = nullptr, bool* recorded = nullptr);
    bool copy_file(const std::filesystem::path& source, const struct stat& info,
                   const std::filesystem::path& target, const std::string& where, bool replace,
                   bool fresh, bool onto_device, const KeptFile* undone, bool* in_target = nullptr);
    bool copy_link(const std::filesystem::path& source, const struct stat& info,
                   const std::filesystem::path& target, const std::string& where, bool replace,
                   bool fresh, const KeptFile* undone);
    bool copy_folder(const std::filesystem::path& source, const struct stat& info,
                     const std::filesystem::path& target, const std::string& where, bool fresh,
                     bool onto_device);
    // Walks a folder being built: links and folders made at once, files handed to the copiers.
    void fill(Building& folder, std::deque<Building>& folders,
              std::filesystem::directory_iterator it, std::error_code cut);
    // The items named in source, each regular file with its sidecars (sidecars_of among
    // listing); a sidecar named along with its photo goes with it.
    std::vector<Group> group(const std::filesystem::path& source,
                             const std::filesystem::path& target,
                             const std::vector<std::string>& names,
                             const std::vector<std::string>& listing, const std::string& where,
                             bool inside, bool here = false);
    // Places groups from source into target, asking about taken names (inside: within a merge,
    // where a folder meets a folder they merge without asking). Loose files go to the copiers,
    // each with its sidecars; done when they are.
    std::vector<Outcome> place_all(const std::filesystem::path& source,
                                   const std::filesystem::path& target,
                                   const std::vector<Group>& groups, const std::string& where,
                                   bool inside);
    // A folder into the folder of the same name that is there: its items in turn, as place_all.
    // made gets what the merge put there that was not there before (what an undo takes away).
    bool merge(const std::filesystem::path& source, const std::filesystem::path& target,
               const std::string& where, std::vector<PlacedItem>& made);
    // TransferRequest::give_back, in the items as they were placed.
    void give_names_back();
    using Arrivals = std::unordered_map<std::string_view, PlacedItem*>;  // by where they were
    // Those of the entries that were in the folder source. A photo and its sidecars get their
    // names together or not at all.
    void give_names_in(std::string_view source, const std::vector<const ChangedName*>& changed,
                       const Arrivals& placed);
    bool copy_data(int from, int to, std::uint64_t size, const std::string& where, bool replace,
                   std::uint64_t& bytes_written);
    // A free hidden name next to target for a temporary; empty with failed set if getrandom fails.
    static std::filesystem::path temporary(const std::filesystem::path& target,
                                           std::error_code& failed);

    // Where to take group's items from: its folder, or fd's path when that is below source, so a
    // link put in its place is not followed. Empty, the error written, when it cannot be opened.
    std::filesystem::path open_folder(const Group& group, const std::filesystem::path& source,
                                      const std::string& where, std::optional<Fd>& fd,
                                      std::error_code* unopened_out = nullptr);

    // The mount points under the request's folder (those the items are on aside), once a move
    // copies.
    void read_mounts();

    struct Mounted {
        std::filesystem::path point;
        bool above;  // the item is on it, in a merged folder
    };

    // The first mount point at, under or above path (its folders' links resolved), as the mount
    // table had it when the move started copying: a move that copies must not carry another
    // disk's files off it. Only the points under the request's folder are looked at; none,
    // nothing resolved.
    [[nodiscard]] std::optional<Mounted> mount_within(const std::filesystem::path& path) const;

    // A move that copies leaves an item a disk is mounted at or in (by the mount table, or
    // mounted at it since): an error for where, and true.
    bool refuse_mounted(const std::filesystem::path& source, const std::string& where);

    const TransferRequest& request_;
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::mutex state_;  // result_, progress_, Building::failed
    TransferResult result_;
    bool track_failed_{false};
    bool failed_overflow_{false};
    std::unordered_map<std::string, KeptFile> put_;  // state_: replace_file()'s, by target
    std::unordered_map<std::string_view, const KeptFile*> given_;  // request_.kept, by KeptFile::to
    std::vector<std::vector<const KeptFile*>> left_;  // of given_: the new files are gone
    ReplacedFiles files_;
    Gone gone_;
    std::unordered_set<std::string> strangers_;
    std::vector<PlacedItem> also_placed_;  // for give_back: sidecars, and folders not complete
    TransferProgress progress_;
    std::size_t active_uploads_{0};  // state_
    std::atomic<bool> cancelled_{false};
    bool copying_{false};  // data is copied (a copy, or a move between file systems)
    bool moving_{false};
    // The destination is an rclone mount, where a rename is a move on the server: items are
    // written under their own names at once, never renamed, replaced or removed.
    bool rclone_{false};
    bool onto_copies_only_{false};
    bool from_phone_{false};
    std::string mounts_;  // mount_table read once at the start of run()
    bool has_gvfs_{false};
    bool has_share_{false};
    std::mutex devices_;
    std::map<dev_t, bool> copies_only_;  // devices_: takes_copies_only() of each disk met
    std::map<dev_t, bool> on_gvfs_;      // devices_: fuse.gvfsd-fuse of each disk met
    std::map<dev_t, bool> on_share_;     // devices_: network share whose originals are set aside
    bool windows_names_{false};          // data is copied to FAT, exFAT or NTFS (windows_names)
    std::filesystem::path source_dir_;   // the request's folder, links resolved
    std::vector<struct stat> around_;  // destination, its ancestors, and active part/merge targets
    std::vector<std::filesystem::path> item_folders_;  // the items', in it or below
    std::optional<OpenFolders> folders_;               // the same, opened when needed
    std::vector<std::filesystem::path> mount_points_;  // under it, once a move copies
    PacedWriter paced_{
        request_.destination.string(), request_.mount_table,
        [this](const std::string& where, const std::error_code& code) { error(where, code); },
        [this] { return cancelled(); }, callbacks_.at_work};

    std::size_t threads_;
    std::mutex jobs_mutex_;
    std::condition_variable work_;  // a job or the end, for the copiers
    std::condition_variable room_;  // room in jobs_, or all done, for the walk
    std::deque<Job> jobs_;
    std::size_t busy_{0};
    bool stopping_{false};
    std::vector<std::thread> copiers_;
};

template <class Ready>
void Engine::wait_for_room(std::unique_lock<std::mutex>& lock, Ready ready) {
    if (ready()) {
        return;
    }
    at_work(false);
    room_.wait(lock, ready);
    at_work(true);
}

void Engine::hand_over(Job job) {
    std::unique_lock lock{jobs_mutex_};
    if (copiers_.empty()) {
        for (std::size_t i = 0; i < threads_; ++i) {
            copiers_.emplace_back([this] { copier(); });
        }
    }
    wait_for_room(lock, [this] { return jobs_.size() < kWaiting; });
    jobs_.push_back(std::move(job));
    lock.unlock();
    work_.notify_one();
}

void Engine::wait_for_copiers() {
    std::unique_lock lock{jobs_mutex_};
    wait_for_room(lock, [this] { return jobs_.empty() && busy_ == 0; });
}

Resolution Engine::ask(const Conflict& conflict) {
    if (!callbacks_.resolve) {
        return Resolution::skip;
    }
    {
        std::unique_lock lock{jobs_mutex_};
        room_.wait(lock, [this] { return jobs_.empty() || busy_ == copiers_.size(); });
    }
    return callbacks_.resolve(conflict);
}

void Engine::copier() {
    bool working = false;  // kept from one file to the next
    for (;;) {
        Job job;
        {
            std::unique_lock lock{jobs_mutex_};
            if (working && jobs_.empty()) {
                working = false;
                at_work(false);
            }
            work_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (jobs_.empty()) {
                return;
            }
            if (!working) {
                working = true;
                at_work(true);
            }
            job = std::move(jobs_.front());
            jobs_.pop_front();
            ++busy_;
        }
        room_.notify_all();
        const bool copied = !cancelled() && job.work();
        if (!copied) {
            fail(job.folder);
        }
        {
            const std::scoped_lock lock{jobs_mutex_};
            --busy_;
        }
        room_.notify_all();
    }
}

void Engine::stop_copiers() {
    {
        const std::scoped_lock lock{jobs_mutex_};
        stopping_ = true;
    }
    work_.notify_all();
    for (std::thread& thread : copiers_) {
        thread.join();
    }
    copiers_.clear();
}

void Engine::count(const std::filesystem::path& path) {
    std::vector<struct stat> active;
    count_in(path, active);
}

// NOLINTNEXTLINE(misc-no-recursion): a folder's depth; a link is copied, never followed
void Engine::count_in(const std::filesystem::path& path, std::vector<struct stat>& active) {
    const std::optional<struct stat> info = status_of(path);
    if (!info) {
        return;
    }
    if (S_ISDIR(info->st_mode)) {
        if (is_around(*info) || std::ranges::any_of(active, [&](const struct stat& ancestor) {
                return same_inode(*info, ancestor);
            })) {
            return;
        }
        active.push_back(*info);
        std::error_code ignored;
        for (std::filesystem::directory_iterator it{path, ignored}, end; !ignored && it != end;
             it.increment(ignored)) {
            const std::filesystem::directory_entry& entry = *it;
            if (cancelled()) {
                break;
            }
            count_in(entry.path(), active);
        }
        active.pop_back();
        return;
    }
    ++progress_.files_total;
    if (S_ISREG(info->st_mode)) {
        progress_.bytes_total += static_cast<std::uint64_t>(info->st_size);
    }
}

std::filesystem::path Engine::temporary(const std::filesystem::path& target,
                                        std::error_code& failed) {
    failed.clear();
    const std::filesystem::path parent = target.parent_path();
    for (;;) {
        std::array<unsigned char, sizeof(std::uint64_t)> bytes{};
        for (std::size_t filled = 0; filled < bytes.size();) {
            const ssize_t got = ::getrandom(bytes.data() + filled, bytes.size() - filled, 0);
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                failed = last_error();
                return {};
            }
            if (got == 0) {
                failed = std::make_error_code(std::errc::io_error);
                return {};
            }
            filled += static_cast<std::size_t>(got);
        }
        std::uint64_t bits = 0;
        std::memcpy(&bits, bytes.data(), bytes.size());
        std::filesystem::path candidate = parent / std::format("{}{:016x}", kTemporary, bits);
        if (!taken(candidate)) {
            return candidate;
        }
    }
}

bool Engine::copy_data(int from, int to, std::uint64_t size, const std::string& where, bool replace,
                       std::uint64_t& bytes_written) {
    bytes_written = 0;
    if (size > kBuffer) {
        posix_fadvise(from, 0, 0, POSIX_FADV_SEQUENTIAL);
    }
    std::optional<DropBehind> drop;
    if (size >= kDropCacheFrom) {
        drop.emplace(from, to, size);
    }
    off_t done = 0;
    // Phones and cameras can report size 0 for non-empty files; read() directly so EOF is real.
    bool fallback = from_phone_;
    std::vector<char> buffer;
    for (;;) {
        if (cancelled()) {
            return false;
        }
        ssize_t copied = 0;
        if (!fallback) {
            copied = copy_file_range(from, nullptr, to, nullptr, kChunk, 0);
            if (copied < 0 &&
                (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)) {
                fallback = true;  // not across these file systems: plain reads and writes
                continue;
            }
            if (copied == 0 && done == 0 && size > 0) {
                fallback = true;  // some file systems copy nothing and give no error
                continue;
            }
        } else {
            buffer.resize(kBuffer);
            copied = read(from, buffer.data(), buffer.size());
            for (ssize_t written = 0; copied > 0 && written < copied;) {
                const ssize_t now =
                    write(to, buffer.data() + written, static_cast<std::size_t>(copied - written));
                if (now < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    error(where, last_error());
                    return false;
                }
                written += now;
            }
        }
        if (copied < 0) {
            if (errno == EINTR) {
                continue;
            }
            error(where, last_error());
            return false;
        }
        if (copied == 0) {
            struct stat source{};
            if (moving_ && std::cmp_not_equal(done, size)) {
                error(where, core::tr("changed while being copied"));
                return false;
            }
            const bool suspicious_size = from_phone_ && is_suspicious_phone_size(size);
            const bool from_device =
                from_phone_ || (fstat(from, &source) == 0 && copies_only(source.st_dev));
            if (from_device) {
                if (std::cmp_less(done, size)) {
                    if (replace) {
                        error(where, core::tr("shorter than the device said: not replaced"));
                        return false;
                    }
                    if (suspicious_size) {
                        warn(where, core::tr("device may have reported the wrong size: check the "
                                             "copy before deleting the original"));
                    } else {
                        error(where, core::tr("shorter than the device said: check the copy before "
                                              "deleting the original"));  // or the size was wrong
                    }
                } else if (std::cmp_greater(done, size)) {
                    if (replace) {
                        error(where, core::tr("longer than the device said: not replaced"));
                        return false;
                    }
                    if (suspicious_size) {
                        warn(where, core::tr("device may have reported the wrong size: check the "
                                             "copy before deleting the original"));
                    } else {
                        error(where, core::tr("longer than the device said: check the copy before "
                                              "deleting the original"));
                    }
                } else if (suspicious_size) {
                    warn(where, core::tr("device may have reported the wrong size: check the copy "
                                         "before deleting the original"));
                }
            }
            if (drop && !drop->finish(done)) {
                error(where, last_error());
                return false;
            }
            bytes_written = static_cast<std::uint64_t>(done);
            return true;
        }
        add_bytes(static_cast<std::uint64_t>(copied));
        done += copied;
        if (drop && !drop->advance(done)) {
            error(where, last_error());
            return false;
        }
    }
}

bool Engine::copy_file(const std::filesystem::path& source, const struct stat& info,
                       const std::filesystem::path& target, const std::string& where, bool replace,
                       bool fresh, bool onto_device, const KeptFile* undone, bool* in_target) {
    // Never through a link, never blocked on a pipe: the file must still be the one lstat saw.
    const Fd from{open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (from.get() < 0) {
        if (errno == ELOOP) {
            error(where, core::tr("changed while being copied"));  // a link now
        } else {
            error(where, last_error());
        }
        return false;
    }
    struct stat opened{};
    if (fstat(from.get(), &opened) != 0 || !S_ISREG(opened.st_mode) ||
        opened.st_dev != info.st_dev || opened.st_ino != info.st_ino) {
        error(where, core::tr("changed while being copied"));
        return false;
    }
    // On gvfs/MTP, files inside a new folder still go through a temporary name and rename, because
    // close() returns before the upload finishes and rename forces the stream to flush or fail.
    const bool direct = rclone_ || (fresh && !onto_device);
    std::filesystem::path part = target;
    if (!direct) {
        std::error_code random_error;
        part = temporary(target, random_error);
        if (part.empty()) {
            error(where, random_error);
            return false;
        }
    }
    const auto size = static_cast<std::uint64_t>(std::max<off_t>(opened.st_size, 0));

    if (onto_device && !direct && !replace && !moving_ && callbacks_.upload) {
        const GvfsDavTarget dav = gvfs_dav_target(mounts_, part);
        if (!dav.mount_point.empty()) {
            if (cancelled()) {
                return false;
            }

            const std::filesystem::path resolved_part =
                dav.mount_point / std::string_view{dav.remote_path}.substr(1);
            std::uint64_t reported = 0;
            begin_upload();
            const UploadResult uploaded = callbacks_.upload(
                UploadRequest{
                    .source_fd = from.get(),
                    .mount_point = dav.mount_point,
                    .remote_path = dav.remote_path,
                    .part_path = resolved_part,
                    .size = size,
                },
                token_, [&](std::uint64_t current) {
                    const std::uint64_t clamped = std::min(current, size);
                    if (clamped > reported) {
                        add_bytes(clamped - reported);
                        reported = clamped;
                    }
                });
            end_upload();
            if (uploaded.status == UploadStatus::cancelled) {
                cancelled_ = true;
                if (uploaded.background_cleanup) {
                    const std::scoped_lock lock{state_};
                    result_.background_cleanup = true;
                }
                return false;
            }
            if (uploaded.status == UploadStatus::failed) {
                error(where, uploaded.error.empty() ? std::string{core::tr("Upload failed")}
                                                    : uploaded.error);
                if (uploaded.background_cleanup) {
                    const std::scoped_lock lock{state_};
                    result_.background_cleanup = true;
                } else if (uploaded.may_have_created) {
                    unlink(resolved_part.c_str());
                }
                return false;
            }
            if (uploaded.status == UploadStatus::done) {
                struct stat after{};
                if (fstat(from.get(), &after) != 0 || after.st_size != opened.st_size ||
                    after.st_mtim.tv_sec != opened.st_mtim.tv_sec ||
                    after.st_mtim.tv_nsec != opened.st_mtim.tv_nsec) {
                    error(where, core::tr("changed while being copied"));
                    unlink(resolved_part.c_str());
                    return false;
                }
                if (token_.cancelled()) {
                    cancelled_ = true;
                    unlink(resolved_part.c_str());
                    return false;
                }
                if (const std::error_code placed = publish(part, target)) {
                    error(where, placed);
                    unlink(resolved_part.c_str());
                    return false;
                }
                if (const VerifiedWrite check = verify_written_file(AT_FDCWD, target.c_str(), size);
                    check.error) {
                    if (check.kept && in_target != nullptr) {
                        *in_target = true;
                    }
                    error(where, check.problem);
                    return false;
                }
                if (reported < size) {
                    add_bytes(size - reported);
                }
                add_file();
                return true;
            }
        }
    }

    Fd to{open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
    if (to.get() < 0) {
        error(where, last_error());
        return false;
    }
    const auto give_up = [&] {
        [[maybe_unused]] const std::error_code closed = to.close_now();
        if (rclone_) {
            incomplete(where, target);
            if (in_target != nullptr) {
                *in_target = true;
            }
        } else {
            unlink(part.c_str());
        }
    };
    // A copy's file waits for its disk (PacedWriter); its room is taken before it is written.
    std::optional<PacedWriter::Room> room;
    if (!moving_ && !replace && !onto_device && size < kDropCacheFrom) {
        room.emplace(paced_, size);
    }
    std::uint64_t written = 0;
    if (!copy_data(from.get(), to.get(), size, where, replace, written)) {
        give_up();
        return false;
    }
    const std::array<timespec, 2> times{info.st_atim, info.st_mtim};
    // A copy is its maker's, so it would run as them: setuid, setgid and sticky go, as with cp.
    // A move between disks keeps them when the file keeps its owner and group too, as with mv;
    // one that cannot (someone else's file) loses them instead of running as its mover.
    const bool same_owner = moving_ && fchown(to.get(), info.st_uid, info.st_gid) == 0;
    mode_t mode = info.st_mode & (same_owner ? 07777U : 0777U);
    // A program that asks before it first runs (an extracted one, a download) still asks as a
    // copy; where its mark cannot go, it loses its execute bits instead.
    if (!copy_origin(from.get(), to.get())) {
        mode &= ~static_cast<mode_t>(S_IXUSR | S_IXGRP | S_IXOTH);
    }
    if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 && on_gvfs(opened.st_dev) &&
        gvfs_invents_execute(from.get(), mounts_)) {
        mode &= ~static_cast<mode_t>(S_IXUSR | S_IXGRP | S_IXOTH);
    }
    fchmod(to.get(), mode);
    futimens(to.get(), times.data());
    // Moving deletes the original next and Replace drops the old target: the new copy must be on
    // disk first.
    if ((moving_ || replace) && fsync(to.get()) != 0) {
        error(where, last_error());
        give_up();
        return false;
    }
    if (moving_ && !fresh && changed(source, info, where)) {
        give_up();
        return false;
    }
    if (!moving_) {
        paced_.copied_to(to.get(), target.parent_path());
    }
    Fd kept{room ? fcntl(to.get(), F_DUPFD_CLOEXEC, 0) : -1};
    if (const std::error_code closed = to.close_now()) {
        error(where, closed);
        give_up();
        return false;
    }
    if (!direct) {
        if (const std::error_code placed =
                replace ? replace_file(part, target) : publish(part, target, &kept)) {
            error(where, placed);
            give_up();
            return false;
        }
    }
    if (onto_device) {
        if (const VerifiedWrite check = verify_written_file(AT_FDCWD, target.c_str(), written);
            check.error) {
            if (check.kept && in_target != nullptr) {
                *in_target = true;
            }
            error(where, check.problem);
            return false;
        }
    }
    if (room && kept.get() >= 0) {
        paced_.add(kept, *room, where);
    }
    if (moving_ && !fresh) {
        remove_original(source, info, target, where, undone);
    }
    add_file();
    return true;
}

bool Engine::copy_link(const std::filesystem::path& source, const struct stat& info,
                       const std::filesystem::path& target, const std::string& where, bool replace,
                       bool fresh, const KeptFile* undone) {
    // Some virtual symlinks (e.g. /proc/self/exe) report st_size == 0, and a target can grow
    // between lstat and readlink: retry with a larger buffer while readlink fills it.
    constexpr std::size_t kMaxLinkLength = std::size_t{1} << 20U;
    const auto hint = static_cast<std::uint64_t>(std::max<off_t>(info.st_size, 0));
    std::size_t capacity =
        hint >= kMaxLinkLength ? kMaxLinkLength : std::max<std::size_t>(hint + 1, 256);
    std::string link;
    for (;;) {
        link.resize(capacity);
        const ssize_t length = readlink(source.c_str(), link.data(), link.size());
        if (length < 0) {
            error(where, last_error());
            return false;
        }
        if (static_cast<std::size_t>(length) < link.size()) {
            link.resize(static_cast<std::size_t>(length));
            break;
        }
        if (capacity >= kMaxLinkLength) {
            error(where, std::make_error_code(std::errc::filename_too_long));
            return false;
        }
        capacity = std::min(capacity * 2, kMaxLinkLength);
    }
    const bool direct = fresh || rclone_;
    std::filesystem::path part = target;
    if (!direct) {
        std::error_code random_error;
        part = temporary(target, random_error);
        if (part.empty()) {
            error(where, random_error);
            return false;
        }
    }
    if (symlink(link.c_str(), part.c_str()) != 0) {
        error(where, last_error());
        return false;
    }
    const std::array<timespec, 2> times{info.st_atim, info.st_mtim};
    utimensat(AT_FDCWD, part.c_str(), times.data(), AT_SYMLINK_NOFOLLOW);
    if (!direct) {
        if (const std::error_code placed =
                replace ? replace_file(part, target) : publish(part, target)) {
            error(where, placed);
            unlink(part.c_str());
            return false;
        }
    }
    if (moving_ && !fresh) {
        remove_original(source, info, target, where, undone);
    }
    add_file();
    return true;
}

void Engine::read_mounts() {
    mount_points_ = mounts_within(source_dir_, every_mount_point(mounts_));
    std::erase_if(mount_points_, [this](const std::filesystem::path& point) {
        return std::ranges::any_of(item_folders_, [&point](const std::filesystem::path& folder) {
            return std::ranges::mismatch(point, folder).in1 == point.end();
        });
    });
}

std::optional<Engine::Mounted> Engine::mount_within(const std::filesystem::path& path) const {
    if (mount_points_.empty()) {
        return std::nullopt;
    }
    const auto inside = [](const std::filesystem::path& inner, const std::filesystem::path& outer) {
        const std::filesystem::path rest = inner.lexically_relative(outer);
        return !rest.empty() && *rest.begin() != "..";
    };
    // A move only goes into real folders under the request's: those need nothing resolved.
    // The request's own path first: it may lie under the resolved one (a link to a folder above).
    std::filesystem::path named;
    const bool opened = path.native().starts_with(kOpenFolders);  // resolved below
    for (const std::filesystem::path& base : {request_.source, source_dir_}) {
        if (!opened && inside(path, base)) {
            named = source_dir_ / path.lexically_relative(base);
            break;
        }
    }
    if (named.empty()) {
        std::error_code error;
        std::filesystem::path folder = std::filesystem::weakly_canonical(path.parent_path(), error);
        named = (error ? path.parent_path() : folder) / path.filename();
    }
    for (const std::filesystem::path& point : mount_points_) {
        if (inside(point, named)) {
            return Mounted{.point = point, .above = false};
        }
        if (inside(named, point)) {
            return Mounted{.point = point, .above = true};  // a merged folder that is mounted
        }
    }
    return std::nullopt;
}

bool Engine::refuse_mounted(const std::filesystem::path& source, const std::string& where) {
    // At the item: by the kernel, so one mounted since the move started counts too.
    if (is_mount_point_at(AT_FDCWD, source.string())) {
        error(where, core::tr("a disk is mounted there: not moved"));
        return true;
    }
    const std::optional<Mounted> mounted = mount_within(source);
    if (!mounted) {
        return false;
    }
    error(where, mounted->above ? core::trf("it is on a disk mounted at {}: not moved",
                                            mounted->point.string())
                                : core::trf("a disk is mounted in {} ({}): not moved",
                                            source.filename().string(), mounted->point.string()));
    return true;
}

bool Engine::copy_folder(const std::filesystem::path& source, const struct stat& info,
                         const std::filesystem::path& target, const std::string& where, bool fresh,
                         bool onto_device) {
    if (fresh) {
        // fill() makes folders inside one being built itself; nothing else asks for one.
        error(where, core::tr("a folder inside a copy: not expected here"));
        return false;
    }
    std::error_code cut;
    auto it = open_dir(source, where, target, cut);
    if (!it) {
        return false;
    }
    // Built under a hidden name and renamed when complete: a cancelled copy leaves no half folder.
    // What is inside goes under its own names at once (nobody sees it before the rename), its
    // files copied by several threads; the folders are finished once every file has arrived.
    // On an rclone mount it is made under its own name at once.
    std::filesystem::path part = target;
    if (!rclone_) {
        std::error_code random_error;
        part = temporary(target, random_error);
        if (part.empty()) {
            error(where, random_error);
            record_failed(where, target);
            return false;
        }
    }
    if (mkdir(part.c_str(), 0700) != 0) {
        error(where, last_error());
        record_failed(where, target);
        return false;
    }
    struct stat part_info{};
    const AroundGuard guard{around_, lstat(part.c_str(), &part_info) == 0 ? &part_info : nullptr};
    const std::size_t names_before = result_.changed_names.size();
    const std::size_t lost_before = result_.changed_names_lost;
    std::deque<Building> folders;  // references stay valid as it grows: the copiers hold some
    Building& top = folders.emplace_back(Building{.source = source,
                                                  .made = part,
                                                  .to = target,
                                                  .info = info,
                                                  .where = where,
                                                  .parent = nullptr,
                                                  .copies_only = onto_device});
    fill(top, folders, std::move(*it), cut);
    wait_for_copiers();
    const auto forget_names = [&] {
        result_.changed_names.resize(names_before);
        result_.changed_names_lost = lost_before;
    };
    const auto give_up = [&] {
        forget_names();
        if (rclone_) {
            incomplete(where, target);
            return;
        }
        // finish() may have stripped write permission; restore it only on folders created in part,
        // stepping through open descriptors with O_NOFOLLOW so no link is ever followed.
        {
            struct OpenStack {
                std::vector<std::pair<const Building*, int>> fds;

                OpenStack() = default;

                ~OpenStack() {
                    for (const auto& [entry, fd] : fds) {
                        close(fd);
                    }
                }

                OpenStack(const OpenStack&) = delete;
                OpenStack& operator=(const OpenStack&) = delete;
                OpenStack(OpenStack&&) = delete;
                OpenStack& operator=(OpenStack&&) = delete;

                void pop() {
                    close(fds.back().second);
                    fds.pop_back();
                }
            } stack;

            for (const Building& building : folders) {
                while (!stack.fds.empty() && stack.fds.back().first != building.parent) {
                    stack.pop();
                }
                int parent_fd = AT_FDCWD;
                std::string name;
                if (building.parent == nullptr) {
                    name = building.made.string();
                } else {
                    if (stack.fds.empty()) {
                        continue;
                    }
                    parent_fd = stack.fds.back().second;
                    name = building.made.filename().string();
                }
                if (const int fd = openat(parent_fd, name.c_str(),
                                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                    fd >= 0) {
                    fchmod(fd, 0700);
                    stack.fds.emplace_back(&building, fd);
                } else if (errno == EACCES) {
                    if (const int at = openat(parent_fd, name.c_str(),
                                              O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                        at >= 0) {
                        chmod(std::format("/proc/self/fd/{}", at).c_str(), 0700);
                        stack.fds.emplace_back(&building, at);
                    }
                }
            }
        }
        std::error_code ignored;
        std::filesystem::remove_all(part, ignored);
    };
    if (cancelled()) {
        give_up();
        return false;
    }
    const bool complete = finish(folders);
    if (moving_ && cancelled()) {
        give_up();
        return false;
    }
    if (rclone_) {
        if (!complete) {
            incomplete(where, target);
        }
    } else if (const std::error_code placed = rename_new(part, target)) {
        error(where, placed);
        give_up();
        record_failed(where, target);
        return false;
    }
    if (!complete) {
        forget_names();  // not among the items, so no undo reaches it
        if (!request_.give_back.empty()) {
            also_placed_.push_back({.from = source, .to = target});
        }
    }
    for (ChangedName& changed : result_.changed_names | std::views::drop(names_before)) {
        changed.path.replace(0, part.native().size(), target.native());
    }
    if (moving_) {
        // Only now: until the rename a cancel or an error drops the copy.
        sync_directory(target.parent_path());
        remove_moved(folders);
    }
    return complete;
}

// NOLINTNEXTLINE(misc-no-recursion): a folder's depth; a link is copied, never followed
void Engine::fill(Building& folder, std::deque<Building>& folders,
                  std::filesystem::directory_iterator it, std::error_code cut) {
    std::error_code ignored;
    const NewNames renamed = windows_names_
                                 ? fitting_names(names_in(folder.source, ignored), {},
                                                 [&folder](const std::string& name) {
                                                     return is_folder_at(folder.source / name);
                                                 })
                                 : NewNames{};
    std::error_code listed;
    for (const std::filesystem::directory_iterator end; !listed && it != end;
         it.increment(listed)) {
        const std::filesystem::directory_entry& entry = *it;
        if (cancelled()) {
            return;
        }
        const std::string name = entry.path().filename().string();
        const auto other = renamed.find(name);
        const bool changes = other != renamed.end();
        const std::string& out_name = changes ? other->second : name;
        const std::filesystem::path target = folder.made / out_name;
        std::string where = std::format("{}/{}", folder.where, name);
        const std::optional<struct stat> info = status_of(entry.path());
        if (!info) {
            error(where, last_error());
            record_failed(where, folder.to / out_name);
            fail(&folder);
            continue;
        }
        if (S_ISREG(info->st_mode)) {
            hand_over({.work =
                           [this, source = entry.path(), target, info = *info,
                            where = std::move(where), changes, &folder] {
                               bool kept = false;
                               if (!copy_file(source, info, target, where, false, true,
                                              folder.copies_only, nullptr, &kept)) {
                                   if (!kept) {
                                       record_failed(where, folder.to / target.filename());
                                   }
                                   return false;
                               }
                               arrived(folder, source.filename().string(), info);
                               if (changes) {
                                   add_renamed(target, source.filename().string());
                               }
                               return true;
                           },
                       .folder = &folder});
        } else if (S_ISDIR(info->st_mode)) {
            const auto loops = [&] {
                if (is_around(*info)) {
                    return true;
                }
                for (const Building* ancestor = &folder; ancestor != nullptr;
                     ancestor = ancestor->parent) {
                    if (same_inode(*info, ancestor->info)) {
                        return true;
                    }
                }
                return false;
            };
            if (loops()) {
                error(where, moving_ ? core::trf("Cannot move {} into itself", name)
                                     : core::trf("Cannot copy {} into itself", name));
                fail(&folder);
                continue;
            }
            if (moving_ && is_mount_point_at(AT_FDCWD, entry.path().string())) {
                // Mounted since the move was looked at: that disk's files stay where they are.
                error(where, core::tr("a disk is mounted there: not moved"));
                fail(&folder);
                continue;
            }
            const std::filesystem::path final_to = folder.to / out_name;
            std::error_code inner_cut;
            auto inner_it = open_dir(entry.path(), where, final_to, inner_cut);
            if (!inner_it) {
                fail(&folder);
                continue;
            }
            if (mkdir(target.c_str(), 0700) != 0) {
                error(where, last_error());
                record_failed(where, final_to);
                fail(&folder);
                continue;
            }
            if (changes) {
                add_renamed(target, name);
            }
            Building& inner = folders.emplace_back(Building{.source = entry.path(),
                                                            .made = target,
                                                            .to = final_to,
                                                            .info = *info,
                                                            .where = std::move(where),
                                                            .parent = &folder,
                                                            .copies_only = folder.copies_only});
            fill(inner, folders, std::move(*inner_it), inner_cut);
        } else if (S_ISLNK(info->st_mode)) {
            if (!copy_link(entry.path(), *info, target, where, false, true, nullptr)) {
                record_failed(where, folder.to / out_name);
                fail(&folder);
                continue;
            }
            arrived(folder, name, *info);
            if (changes) {
                add_renamed(target, name);
            }
        } else {
            error(where, core::tr("a special file (device, socket, pipe): not copied"));
            fail(&folder);
        }
    }
    if (!listed) {
        listed = cut;
    }
    if (listed) {
        error(folder.where, listed);
        record_failed(folder.where, folder.to);
        fail(&folder);
    }
}

bool Engine::finish(std::deque<Building>& folders) {
    // folders is in walking order, every folder before those inside it: backwards, the deepest
    // come first, and a folder's date is set after nothing more is made in it.
    for (Building& building : std::views::reverse(folders)) {
        if (moving_ && cancelled()) {
            return false;
        }
        bool failed = false;
        {
            const std::scoped_lock lock{state_};
            failed = building.failed;
            if (failed && building.parent != nullptr) {
                building.parent->failed = true;  // incomplete inside: so is the folder around it
            }
        }
        if (moving_) {
            sync_directory(building.made);  // its files are removed from the source later
        }
        // As cp and mv: a copied folder keeps its sticky bit, and the setgid it took from the
        // folder it was made in, not its own; a moved one keeps all with its owner and group.
        const bool same_owner = moving_ && chown(building.made.c_str(), building.info.st_uid,
                                                 building.info.st_gid) == 0;
        mode_t mode = building.info.st_mode & (same_owner ? 07777 : 01777);
        struct stat made{};
        if (!same_owner && stat(building.made.c_str(), &made) == 0) {
            mode |= made.st_mode & S_ISGID;
        }
        chmod(building.made.c_str(), mode);
        const std::array<timespec, 2> times{building.info.st_atim, building.info.st_mtim};
        utimensat(AT_FDCWD, building.made.c_str(), times.data(), 0);
    }
    const std::scoped_lock lock{state_};
    return !folders.front().failed;
}

void Engine::remove_moved(std::deque<Building>& folders) {
    for (Building& building : std::views::reverse(folders)) {
        const Fd at{open(building.source.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        if (at.get() < 0) {
            error(building.where, last_error());
            building.failed = true;
        }
        const bool share = at.get() >= 0 && on_share(building.info.st_dev);
        for (const Arrived& file : building.arrived) {
            if (at.get() < 0) {
                break;
            }
            const std::optional<struct stat> seen = fresh_status_of(at.get(), file.name.c_str());
            if (!seen) {
                if (errno != ENOENT) {
                    error(std::format("{}/{}", building.where, file.name), last_error());
                    building.failed = true;
                }
                continue;
            }
            // Written to since it was copied: the newer one stays.
            if (!file.same(*seen)) {
                error(std::format("{}/{}", building.where, file.name),
                      core::tr("changed while being copied"));
                building.failed = true;
            } else if (share) {
                if (const std::string problem = remove_aside(at.get(), file.name, *seen);
                    !problem.empty()) {
                    error(std::format("{}/{}", building.where, file.name), problem);
                    building.failed = true;
                }
            } else if (unlinkat(at.get(), file.name.c_str(), 0) != 0) {
                error(std::format("{}/{}", building.where, file.name), last_error());
                building.failed = true;
            }
        }
        if (!building.failed && rmdir(building.source.c_str()) != 0) {
            error(building.where, last_error());
            building.failed = true;
        }
        if (building.failed && building.parent != nullptr) {
            building.parent->failed = true;
        }
    }
}

std::vector<Group> Engine::group(const std::filesystem::path& source,
                                 const std::filesystem::path& target,
                                 const std::vector<std::string>& names,
                                 const std::vector<std::string>& listing, const std::string& where,
                                 bool inside, bool here) {
    const SidecarIndex sidecars{listing};
    const bool skip_taken = !inside && !here && request_.skip_taken_sidecars;
    std::unordered_set<std::string_view> named;
    if (skip_taken) {
        named.insert(names.begin(), names.end());
    }
    std::vector<Group> groups;
    for (const std::string& name : names) {
        Group group{.name = name, .info = {}, .sidecars = {}};
        const std::optional<struct stat> info = status_of(source / name);
        const KeptFile* const own = given(source / name);
        const auto sidecars_of_own = [&] {
            const auto after = static_cast<std::size_t>(own - request_.kept.data()) + 1;
            return request_.kept | std::views::drop(after) |
                   std::views::take_while(&KeptFile::sidecar);
        };
        if (!info) {
            if (own == nullptr || own->trashed.empty()) {
                const std::string item_where =
                    where.empty() ? name : std::format("{}/{}", where, name);
                error(item_where, last_error());
                if (gone_(source / name)) {
                    settle(source / name);
                } else {
                    const auto other =
                        !inside ? request_.new_names.find(name) : request_.new_names.end();
                    record_failed(
                        item_where,
                        target / (other != request_.new_names.end() ? other->second : name));
                }
            }
            if (own != nullptr) {
                // Its sidecars go back each on its own.
                std::vector<const KeptFile*>& left = left_.emplace_back();
                if (!own->trashed.empty()) {
                    left.push_back(own);
                }
                for (const KeptFile& file : sidecars_of_own()) {
                    if (const std::optional<struct stat> there = status_of(file.to)) {
                        groups.push_back(
                            {.name = file.to.filename().string(), .info = *there, .sidecars = {}});
                    } else if (!file.trashed.empty()) {
                        left.push_back(&file);
                    } else if (gone_(file.to)) {
                        settle(file.key());
                    }
                }
            }
            continue;
        }
        group.info = *info;
        if (own != nullptr) {
            for (const KeptFile& file : sidecars_of_own()) {
                if (taken(file.to)) {
                    group.sidecars.push_back(file.to.filename().string());
                } else if (!file.trashed.empty()) {
                    group.left.push_back(&file);
                } else {
                    settle(file.key());
                }
            }
        } else if (S_ISREG(info->st_mode)) {
            group.sidecars = going_along(sidecars, source, name);
            if (skip_taken && !group.sidecars.empty()) {
                const auto other = request_.new_names.find(name);
                const std::string& wanted =
                    other != request_.new_names.end() ? other->second : name;
                std::erase_if(group.sidecars, [&](const std::string& sidecar) {
                    if (named.contains(sidecar)) {
                        return false;
                    }
                    std::string as = sidecar_name(sidecar, name, wanted);
                    if (windows_names_) {
                        as = fitting(std::move(as));
                    }
                    return taken(target / as);
                });
            }
        }
        groups.push_back(std::move(group));
    }
    std::unordered_set<std::string_view> following;
    for (const Group& group : groups) {
        following.insert(group.sidecars.begin(), group.sidecars.end());
    }
    std::erase_if(groups,
                  [&following](const Group& item) { return following.contains(item.name); });
    return groups;
}

std::filesystem::path Engine::open_folder(const Group& group, const std::filesystem::path& source,
                                          const std::string& where, std::optional<Fd>& fd,
                                          std::error_code* unopened_out) {
    if (group.folder.empty()) {
        return source;
    }
    std::error_code unopened;
    fd.emplace(folders_->open(group.folder, unopened));
    if (fd->get() < 0) {
        if (unopened_out != nullptr) {
            *unopened_out = unopened;
        }
        error(where, unopened);
        return {};
    }
    return std::format("{}{}", kOpenFolders, fd->get());
}

// NOLINTNEXTLINE(misc-no-recursion): a folder's depth; a link is copied, never followed
std::vector<Outcome> Engine::place_all(const std::filesystem::path& source,
                                       const std::filesystem::path& target,
                                       const std::vector<Group>& groups, const std::string& where,
                                       bool inside) {
    // Loose files are copied by the copiers, each with its sidecars, while the next ones are
    // looked at: the names they will take are claimed here, before they exist on the disk.
    std::set<std::string> claimed;
    const std::optional<struct stat> into = folder_status_of(target);
    const bool onto_device = into && copies_only(into->st_dev);
    const auto taken_here = [&](const std::string& name) {
        return claimed.contains(name) || taken(target / name);
    };
    const bool several =
        std::ranges::any_of(groups, [](const Group& group) { return !group.folder.empty(); });

    // Items of several folders: what they put there, by folded name, so none replaces another.
    struct Own {
        std::string name;
        std::string_view folder;
    };

    std::unordered_map<std::string, Own> own;
    // The photos their sidecars belong to, folded, and the folders those came from.
    std::unordered_map<std::string, std::set<std::string_view>> edited;
    std::unordered_map<std::string, int> last_numbers;
    const auto claim = [&](const std::string& name, const Group& group) {
        claimed.insert(name);
        if (several) {
            own.insert_or_assign(folded(name), Own{.name = name, .folder = group.folder});
            for (std::string& photo : photos_of(name)) {
                edited[std::move(photo)].insert(group.folder);
            }
        }
    };
    const auto is_own = [&](const std::string& name) {
        const auto it = own.find(folded(name));
        if (it == own.end()) {
            return false;
        }
        if (claimed.contains(name)) {
            return true;
        }
        wait_for_copiers();  // only a file that arrived tells whether case counts here
        const std::optional<struct stat> mine = status_of(target / it->second.name);
        const std::optional<struct stat> there = status_of(target / name);
        return mine && there && mine->st_dev == there->st_dev && mine->st_ino == there->st_ino;
    };
    // Whether name would pair a photo with a sidecar of another folder than kept.
    const auto strays = [&](const std::string& name, std::optional<std::string_view> kept) {
        const auto sidecars = edited.find(folded(name));
        return (sidecars != edited.end() &&
                std::ranges::any_of(sidecars->second,
                                    [&](std::string_view folder) { return folder != kept; })) ||
               (!own.empty() && std::ranges::any_of(photos_of(name), [&](const std::string& photo) {
                   const auto it = own.find(photo);
                   return it != own.end() && it->second.folder != kept;
               }));
    };
    for (const Group& group : groups) {
        if (several && group.here) {
            claim(group.name, group);
            for (const std::string& sidecar : group.sidecars) {
                claim(sidecar, group);
            }
        }
    }
    // The name each item is to have here, before any question: its own, the request's for it, or
    // one the disk accepts.
    std::vector<std::string> wanted_names;
    std::vector<std::string> names;  // sidecars' too
    for (const Group& group : groups) {
        const auto other = request_.new_names.find(group.name);
        const bool given = !inside && other != request_.new_names.end();
        const std::string& name = wanted_names.emplace_back(given ? other->second : group.name);
        names.push_back(name);
        for (const std::string& sidecar : group.sidecars) {
            names.push_back(sidecar_name(sidecar, group.name, name));
        }
    }
    NewNames renamed;
    if (windows_names_) {
        // Over the whole folder, so an item gets the same name whatever is copied along with it.
        std::unordered_set<std::string_view> chosen;
        std::unordered_set<std::string_view> folders;
        for (const Group& group : groups) {
            chosen.insert(group.name);
            chosen.insert(group.sidecars.begin(), group.sidecars.end());
            if (S_ISDIR(group.info.st_mode)) {
                folders.insert(group.name);
            }
        }
        std::error_code ignored;
        std::vector<std::string> others =
            several ? std::vector<std::string>{} : names_in(source, ignored);
        std::erase_if(others, [&](const std::string& name) { return chosen.contains(name); });
        renamed = fitting_names(names, std::move(others), [&](const std::string& name) {
            return folders.contains(name) || is_folder_at(source / name);
        });
    }
    // There, Keep both leaves the names of later items alone (folded: case does not count).
    std::unordered_set<std::string> planned;
    if (windows_names_) {
        for (const std::string& name : names) {
            const auto other = renamed.find(name);
            planned.insert(folded(other == renamed.end() ? name : other->second));
        }
    }
    const auto free_here = [&](const std::string& name) {
        return (planned.empty() || !planned.contains(folded(name))) && !taken_here(name);
    };
    // The sidecars there before anything is placed (TransferResult::strangers).
    std::vector<std::string> there_before;
    if (!result_.no_undo && std::ranges::any_of(groups, [](const Group& group) {
            return S_ISREG(group.info.st_mode);
        })) {
        std::error_code ignored;
        there_before = names_in(target, ignored);
    }
    const SidecarIndex sidecars_before{there_before};
    std::vector<Outcome> outcomes(groups.size());  // state_
    for (std::size_t index = 0; index < groups.size(); ++index) {
        const Group& group = groups[index];
        if (cancelled()) {
            break;
        }
        if (moving_ && group.here) {
            continue;
        }
        if (const KeptFile* const file = given(source / group.name);
            file != nullptr && !file->trashed.empty() && find_replaced(*file) != InTrash::here) {
            settle_all(source, group);
            const std::scoped_lock lock{state_};
            ++result_.gone;  // nothing to put in its place: it stays
            continue;
        }
        const bool folder = S_ISDIR(group.info.st_mode);
        const std::string label = group.label(group.name, where);
        const auto other = renamed.find(wanted_names[index]);
        const bool changes = other != renamed.end();
        const std::string wanted = changes ? other->second : wanted_names[index];
        std::string name = wanted;
        // Under the photo's wanted name, a sidecar may have been given one apart from it.
        std::unordered_map<std::string, std::string> apart;
        for (const std::string& sidecar : group.sidecars) {
            const auto its = renamed.find(sidecar_name(sidecar, group.name, wanted_names[index]));
            if (its != renamed.end()) {
                apart.emplace(sidecar, its->second);
            }
        }
        const auto sidecar_target = [&group, wanted, apart = std::move(apart)](
                                        const std::string& sidecar, const std::string& as) {
            const auto its = apart.find(sidecar);
            return as == wanted && its != apart.end() ? its->second
                                                      : sidecar_name(sidecar, group.name, as);
        };
        const auto any_name = [&](const auto& matches) {
            return matches(name) ||
                   std::ranges::any_of(group.sidecars, [&](const std::string& sidecar) {
                       return matches(sidecar_target(sidecar, name));
                   });
        };
        const bool short_name = any_name(may_be_short_name);
        if (windows_names_ && short_name) {
            wait_for_copiers();  // a file on its way may get this short name
        }
        const bool other_file = short_name && any_name([&](const std::string& as) {
                                    return is_other_short_name(target, as);
                                });
        bool with_own = other_file || strays(name, group.folder) || is_own(name);
        bool conflict = with_own || taken_here(name);
        for (const std::string& sidecar : group.sidecars) {
            const std::string as = sidecar_target(sidecar, name);
            with_own = with_own || strays(as, group.folder) || is_own(as);
            conflict = conflict || with_own || taken_here(as);
        }
        // A redo finds nothing in its way but what its undo brought back.
        const auto came_back = [&] {
            bool any = false;
            const auto still = [&](const std::string& file, const std::string& as) {
                if (!taken(target / as)) {
                    return true;
                }
                any = true;
                const KeptFile* const undone = given(source / file);
                return undone != nullptr && is_still(target / as, undone->there);
            };
            return still(group.name, name) &&
                   std::ranges::all_of(group.sidecars,
                                       [&](const std::string& sidecar) {
                                           return still(sidecar, sidecar_target(sidecar, name));
                                       }) &&
                   any;
        };
        bool replace = false;
        bool merging = false;
        if (conflict) {
            const std::optional<struct stat> there = status_of(target / name);
            const bool main_exists = there.has_value();
            const bool main_folder = there && S_ISDIR(there->st_mode);
            std::string conflict_name = name;
            bool sidecar_folder = false;
            for (const std::string& sidecar : group.sidecars) {
                const std::string as = sidecar_target(sidecar, name);
                if (const std::optional<struct stat> side_there = status_of(target / as)) {
                    if (!main_exists && conflict_name == name) {
                        conflict_name = as;
                    }
                    if (S_ISDIR(side_there->st_mode)) {
                        sidecar_folder = true;
                        if (!main_folder) {
                            conflict_name = as;
                        }
                    }
                }
            }
            const bool there_folder = main_folder || sidecar_folder;
            const bool keeps = !there_folder && files_.keeps(target);
            Resolution resolution = Resolution::keep_both;
            if (with_own) {
                // Another item of this request has the name, or it is another file's short name.
            } else if (inside && folder && main_folder) {
                resolution = Resolution::replace;  // the merge asked for goes on inside
            } else if (keeps && !request_.kept.empty() && came_back()) {
                resolution = Resolution::replace;  // a redo: the file the undo brought back
            } else if (!group.here) {
                resolution = ask({.name = conflict_name,
                                  .destination = target,
                                  .directory = folder,
                                  .target_directory = there_folder,
                                  .kept = keeps});
            }
            if (resolution == Resolution::cancel) {
                cancelled_ = true;
                break;
            }
            if (resolution == Resolution::skip) {
                continue;
            }
            if (resolution == Resolution::keep_both) {
                // Many folders may hold the same name: go on after the last number given.
                int& number = last_numbers.try_emplace(wanted, 1).first->second;
                while (true) {
                    name = numbered(wanted, folder, ++number);
                    bool free = free_here(name) && !strays(name, std::nullopt);
                    for (const std::string& sidecar : group.sidecars) {
                        const std::string as = sidecar_target(sidecar, name);
                        free = free && free_here(as) && !strays(as, std::nullopt);
                    }
                    if (free) {
                        break;
                    }
                }
            } else if (rclone_ && !(folder && main_folder)) {
                error(label, core::tr("an rclone mount does not replace files: not copied"));
                continue;
            } else if (onto_device && !(folder && main_folder)) {
                error(label, core::tr("files on a phone or network folder are not replaced: "
                                      "not copied"));
                continue;
            } else if (sidecar_folder) {
                error(group.label(conflict_name, where),
                      core::tr("a folder has its name; a file does not replace a folder"));
                continue;
            } else {
                replace = true;
                merging = folder && main_folder;
            }
        }
        claim(name, group);
        for (const std::string& sidecar : group.sidecars) {
            claim(sidecar_target(sidecar, name), group);
        }
        {
            const std::scoped_lock lock{state_};
            progress_.current = name;
            report_locked();
        }
        if (merging) {
            // Here, once the loose files before it are done, so errors come in order.
            wait_for_copiers();
            std::optional<Fd> opened;
            std::error_code unopened;
            const std::filesystem::path from = open_folder(group, source, label, opened, &unopened);
            if (from.empty()) {
                if (retryable_open(unopened)) {
                    record_failed(label, target / name);
                }
                continue;
            }
            Outcome& outcome = outcomes[index];
            outcome.merged = true;
            const std::size_t kept = result_.kept.size();
            if (merge(from / group.name, target / name, label, outcome.made)) {
                outcome.name = name;
            }
            if (opened) {
                for (PlacedItem& made : outcome.made) {
                    made.from = group.in(source) / made.from.lexically_relative(from);
                }
                for (KeptFile& file : result_.kept | std::views::drop(kept)) {
                    file.from = group.in(source) / file.from.lexically_relative(from);
                }
            }
            continue;
        }
        // The photo first, its sidecars only once it arrived.
        // NOLINTNEXTLINE(misc-no-recursion): place merges, a merge places: a folder's depth
        auto item = [this, &source, &target, &group, &outcomes, &sidecars_before, sidecar_target,
                     index, name, label, where, replace, changes = changes || other_file,
                     onto_device] {
            const bool keeps = replace && files_.keeps(target);
            bool there = replace && taken(target / name);
            if (replace) {
                for (const std::string& sidecar : group.sidecars) {
                    if (const std::optional<struct stat> side_info =
                            status_of(target / sidecar_target(sidecar, name))) {
                        if (S_ISDIR(side_info->st_mode)) {
                            error(group.label(sidecar, where),
                                  core::tr(
                                      "a folder has its name; a file does not replace a folder"));
                            return false;
                        }
                        there = true;
                    }
                }
            }
            std::optional<Fd> opened;
            std::error_code unopened;
            const std::filesystem::path from = open_folder(group, source, label, opened, &unopened);
            if (from.empty()) {
                if (retryable_open(unopened)) {
                    record_failed(label, target / name);
                    for (const std::string& sidecar : group.sidecars) {
                        record_failed(group.label(sidecar, where),
                                      target / sidecar_target(sidecar, name));
                    }
                }
                return false;
            }
            std::vector<KeptFile> files;
            const auto place_one = [&](const std::string& file, const std::string& as,
                                       const std::string& called, bool* recorded = nullptr) {
                std::optional<KeptFile> placed =
                    place_file(from / file, target / as, called, replace, onto_device, recorded);
                if (!placed) {
                    return false;
                }
                placed->from = group.in(source) / file;
                files.push_back(std::move(*placed));
                return true;
            };
            bool recorded = false;
            if (!place_one(group.name, name, label, &recorded)) {
                if (recorded) {
                    for (const std::string& sidecar : group.sidecars) {
                        record_failed(group.label(sidecar, where),
                                      target / sidecar_target(sidecar, name));
                    }
                }
                return false;  // the photo did not arrive: its sidecars stay with it
            }
            if (changes) {
                add_renamed();
            }
            for (const std::string& sidecar : group.sidecars) {
                if (!cancelled() && place_one(sidecar, sidecar_target(sidecar, name),
                                              group.label(sidecar, where))) {
                    if (!there && !request_.give_back.empty()) {
                        const std::scoped_lock lock{state_};
                        also_placed_.push_back(
                            {.from = from / sidecar, .to = target / sidecar_target(sidecar, name)});
                    }
                    if (changes) {
                        add_renamed();
                    }
                } else if (request_.undo && given(source / sidecar) == nullptr) {
                    const std::scoped_lock lock{state_};
                    result_.left.push_back({.from = target / sidecar_target(sidecar, name),
                                            .to = group.in(source) / sidecar});
                }
            }
            if (const auto back = std::ranges::find_if(
                    files, [](const KeptFile& file) { return file.there.inode != 0; });
                back != files.end()) {
                const std::scoped_lock lock{state_};
                result_.brought_back.push_back(back->from);
            }
            bring_back_alone(group.left);
            const bool undoing = !request_.kept.empty();
            const bool any_kept = undoing || std::ranges::any_of(files, [](const KeptFile& file) {
                                      return !file.trashed.empty();
                                  });
            if (any_kept && !moving_) {
                for (KeptFile& file : files) {
                    file.there = id_of(file.to);
                }
            }
            const std::scoped_lock lock{state_};
            outcomes[index].name = name;
            outcomes[index].replaced = any_kept || (there && !keeps);
            if (!outcomes[index].replaced && S_ISREG(group.info.st_mode)) {
                for (const std::string& sidecar : sidecars_before.of(name)) {
                    result_.strangers.push_back(target / sidecar);
                }
            }
            if (any_kept) {
                add_kept(result_, files);
            }
            result_.replaced += there && !keeps ? 1 : 0;
            return true;
        };
        if (copying_ && S_ISREG(group.info.st_mode) && !(windows_names_ && short_name)) {
            hand_over({.work = std::move(item), .folder = nullptr});
        } else {
            // A folder (its own files go to the copiers), a link, a rename: here, once the
            // loose files before it are done, so errors come in order.
            wait_for_copiers();
            item();
        }
    }
    wait_for_copiers();
    return outcomes;
}

// NOLINTNEXTLINE(misc-no-recursion): a folder's depth; a link is copied, never followed
bool Engine::merge(const std::filesystem::path& source, const std::filesystem::path& target,
                   const std::string& where, std::vector<PlacedItem>& made) {
    if (is_phone_path(mounts_, target)) {
        error(where, phone_read_only_text());
        return false;
    }
    if (moving_ && is_mount_point_at(AT_FDCWD, source.string())) {
        error(where, core::tr("a disk is mounted there: not moved"));  // mounted since it started
        return false;
    }
    // By their dates only at the end: in a snapshot's folder with the same dates files may differ.
    const auto one_folder = [&source, &target](const auto& same) {
        struct stat from{};
        struct stat to{};
        return lstat(source.c_str(), &from) == 0 && lstat(target.c_str(), &to) == 0 &&
               same(from, to);
    };
    // The disk of the folders merged may be another one than the request's.
    struct stat from_info{};
    const bool has_from = lstat(source.c_str(), &from_info) == 0;
    struct stat to_info{};
    const bool has_to = lstat(target.c_str(), &to_info) == 0;
    if (has_from && is_around(from_info)) {
        error(where, moving_ ? core::trf("Cannot move {} into itself", source.filename().string())
                             : core::trf("Cannot copy {} into itself", source.filename().string()));
        return false;
    }
    if (moving_ && has_from && copies_only(from_info.st_dev)) {
        const std::scoped_lock lock{state_};
        result_.errors.push_back(copy_instead(source));
        return false;
    }
    if (moving_ && has_to && copies_only(to_info.st_dev)) {
        const std::scoped_lock lock{state_};
        result_.errors.push_back(copy_instead(target));
        return false;
    }
    if (moving_ && has_from && has_to && same_inode(from_info, to_info)) {
        error(where, std::make_error_code(std::errc::file_exists));
        return false;
    }
    const AroundGuard guard{around_, has_to ? &to_info : nullptr};
    std::error_code listed;
    std::vector<std::string> names = names_in(source, listed);
    if (listed) {
        error(where, listed);
        record_failed(where, target);
        return false;
    }
    std::ranges::sort(names);
    const std::vector<Group> groups = group(source, target, names, names, where, true);
    const std::vector<Outcome> outcomes = place_all(source, target, groups, where, true);
    bool complete = groups.size() == names.size() - [&] {
        std::size_t sidecars = 0;
        for (const Group& g : groups) {
            sidecars += g.sidecars.size();
        }
        return sidecars;
    }();
    for (std::size_t index = 0; index < groups.size(); ++index) {
        const Outcome& outcome = outcomes[index];
        complete = complete && outcome.name.has_value();
        if (outcome.merged) {
            made.insert(made.end(), outcome.made.begin(), outcome.made.end());
        } else if (outcome.name && !outcome.replaced) {
            made.push_back({.from = source / groups[index].name, .to = target / *outcome.name});
        }
    }
    if (moving_ && complete && one_folder(maybe_same)) {
        error(where, std::make_error_code(std::errc::file_exists));
        return false;
    }
    if (moving_ && complete && rmdir(source.c_str()) != 0) {
        error(where, last_error());
    }
    return complete;
}

std::optional<KeptFile> Engine::place_file(const std::filesystem::path& source,
                                           const std::filesystem::path& target,
                                           const std::string& where, bool replace, bool onto_device,
                                           bool* recorded) {
    const KeptFile* const undone = given(source);
    const bool replaced = undone != nullptr && !undone->trashed.empty();
    const bool returns = replaced && is_still(undone->trashed, undone->was);
    if (replaced && !returns) {
        const std::scoped_lock lock{state_};
        ++result_.gone;
    }
    bool swapped = false;
    if (returns && !copying_) {
        // The old file back in one step; the one to move is in the trash for a moment.
        const std::error_code failed = exchange(undone->trashed, source);
        if (failed && !no_exchange(failed)) {
            error(where, failed);
            return std::nullopt;
        }
        swapped = !failed;
    }
    const bool placed = place(swapped ? undone->trashed : source, target, where, replace, false,
                              onto_device, returns && !swapped ? undone : nullptr, recorded);
    if (placed && returns && !swapped && !taken(source)) {
        bring_back(*undone, where, false);
    }
    if (swapped) {
        if (placed) {
            unlink(info_file_of(undone->trashed).c_str());
        } else if (const std::error_code failed = exchange(undone->trashed, source)) {
            error(where, failed);
        }
    }
    if (!placed) {
        return std::nullopt;
    }
    if (undone != nullptr && (swapped || !returns)) {
        settle(undone->key());
    }
    KeptFile file{.from = source, .to = target, .trashed = {}, .was = {}, .there = {}};
    if (replace) {
        const std::scoped_lock lock{state_};
        if (auto put = put_.extract(target.native())) {
            file.trashed = std::move(put.mapped().trashed);
            file.was = put.mapped().was;
        }
    }
    if (returns && moving_ && is_still(source, undone->was)) {
        file.there = undone->was;
    }
    return file;
}

// NOLINTNEXTLINE(misc-no-recursion): a folder's depth; a link is copied, never followed
bool Engine::place(const std::filesystem::path& source, const std::filesystem::path& target,
                   const std::string& where, bool replace, bool fresh, bool onto_device,
                   const KeptFile* undone, bool* recorded) {
    if (cancelled()) {
        return false;
    }
    const auto fail_here = [&] {
        record_failed(where, target);
        if (recorded != nullptr) {
            *recorded = true;
        }
        return false;
    };
    struct stat info{};
    if (lstat(source.c_str(), &info) != 0) {
        error(where, last_error());
        return fail_here();
    }
    struct stat existing{};
    const bool has_existing = replace && lstat(target.c_str(), &existing) == 0;
    const bool folder = S_ISDIR(info.st_mode);
    if (folder && is_around(info)) {
        error(where, moving_ ? core::trf("Cannot move {} into itself", source.filename().string())
                             : core::trf("Cannot copy {} into itself", source.filename().string()));
        return false;
    }
    if (has_existing && folder != S_ISDIR(existing.st_mode)) {
        error(where, folder ? core::tr("a file has its name; a folder does not replace a file")
                            : core::tr("a folder has its name; a file does not replace a folder"));
        return false;
    }
    if (moving_ && has_existing && maybe_same(info, existing)) {
        error(where, std::make_error_code(std::errc::file_exists));  // it would remove itself
        return false;
    }
    if (has_existing && S_ISLNK(info.st_mode)) {
        const std::filesystem::path target_dir = target.parent_path();
        const std::string target_name = target.filename().string();
        struct stat dest_dir{};
        if (stat(target_dir.c_str(), &dest_dir) == 0 &&
            (link_leads_to(source, source.parent_path(), dest_dir, target_name, &existing) ||
             link_leads_to(source, target_dir, dest_dir, target_name, &existing))) {
            {
                const std::scoped_lock lock{state_};
                result_.errors.push_back(
                    core::trf("{}: the link leads to what it would replace", where));
            }
            return false;
        }
    }
    if (has_existing && folder) {
        std::vector<PlacedItem> made;  // place_all merges itself and keeps these
        return merge(source, target, where, made);
    }
    if (!copying_) {
        // A move on one file system: a rename, at once.
        const std::error_code moved =
            replace ? replace_file(source, target) : rename_new(source, target);
        if (!moved) {
            add_file();
            return true;
        }
        if (moved != std::errc::cross_device_link) {
            error(where, moved);
            return fail_here();
        }
        if (rclone_) {
            error(where, core::tr("an rclone mount takes copies only: not moved"));
            return false;
        }
        copying_ = true;  // another mount of the same disk (a bind mount): copy from here on
        read_mounts();    // on this thread: no copier runs while a move renames
    }
    if (moving_ && refuse_mounted(source, where)) {
        return false;  // each item a move copies, the merged ones too
    }
    const bool copies_only_target = onto_device || onto_copies_only_;
    if (folder) {
        return copy_folder(source, info, target, where, fresh, copies_only_target);
    }
    if (S_ISREG(info.st_mode)) {
        bool kept = false;
        const bool ok = copy_file(source, info, target, where, replace, fresh, copies_only_target,
                                  undone, &kept);
        return ok || (!kept && fail_here());
    }
    if (S_ISLNK(info.st_mode)) {
        return copy_link(source, info, target, where, replace, fresh, undone) ? true : fail_here();
    }
    error(where, core::tr("a special file (device, socket, pipe): not copied"));
    return false;
}

TransferResult Engine::run() {
    const TransferRequest& r = request_;
    moving_ = r.kind == TransferKind::move;
    track_failed_ = (r.kind == TransferKind::copy || r.kind == TransferKind::move) && !r.undo &&
                    !r.from_archive && r.kept.empty();
    for (const KeptFile& file : r.kept) {
        given_.emplace(file.to.native(), &file);
    }
    if (const std::optional<FstabMount> missing = missing_mount(r.fstab, r.destination)) {
        result_.refused = unmounted_text(*missing);
        return finished();
    }
    mounts_ = read_proc_file(r.mount_table);
    has_gvfs_ = mounts_.contains("fuse.gvfsd-fuse");
    has_share_ = mounts_.contains("nfs") || mounts_.contains("cifs") || mounts_.contains("smb3") ||
                 mounts_.contains("fuse.sshfs");
    if (is_phone_path(mounts_, r.destination) || (moving_ && is_phone_path(mounts_, r.source))) {
        result_.refused = phone_read_only_text();
        return finished();
    }
    std::optional<struct stat> to = folder_status_of(r.destination);
    if (!to && r.make_destination) {
        std::error_code made;
        std::filesystem::create_directories(r.destination, made);
        to = folder_status_of(r.destination);
    }
    if (!to || !S_ISDIR(to->st_mode)) {
        result_.refused = core::trf("{} is not a folder", r.destination.string());
        return finished();
    }
    DirPins pins;
    pins.pin(r.destination);
    pins.pin(r.source);
    pins.pin_entries(r.source, r.names);
    std::error_code ignored;
    const std::filesystem::path source_dir = std::filesystem::weakly_canonical(r.source, ignored);
    const std::filesystem::path target_dir =
        std::filesystem::weakly_canonical(r.destination, ignored);
    const auto is_target = [&](const std::filesystem::path& folder) {
        const std::optional<struct stat> info = folder_status_of(folder);
        return folder == target_dir || (info && same_inode(*info, *to));
    };
    const bool same_folder = is_target(source_dir);
    std::optional<std::string> stays;
    if (moving_) {
        const std::string below = target_dir.lexically_relative(source_dir).string();
        stays = below == "." ? "" : below;
    }
    Picked picked = by_folder(source_dir, r.names, stays);
    from_phone_ = is_phone_path(mounts_, r.source);
    for (const ItemsIn& items : picked.folders) {
        const std::filesystem::path folder =
            items.folder.empty() ? source_dir : source_dir / items.folder;
        bool folder_is_phone = !items.folder.empty() && is_phone_path(mounts_, folder);
        if (!folder_is_phone && is_phone_mount_root(mounts_, folder)) {
            folder_is_phone = std::ranges::any_of(items.names, [&](const std::string& name) {
                return is_phone_path(mounts_, folder / name, false);
            });
        }
        if (folder_is_phone) {
            from_phone_ = true;
            if (moving_) {
                result_.refused = phone_read_only_text();
                return finished();
            }
        }
    }
    if (from_phone_) {
        threads_ = 1;  // Phones and cameras serialize transfers; copy one file at a time.
    }
    result_.errors = std::move(picked.errors);
    for (const std::string& path : picked.stat_failed) {
        const std::size_t slash = path.rfind('/');
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        const auto other = r.new_names.find(name);
        record_failed(path, r.destination / (other != r.new_names.end() ? other->second : name));
    }
    const bool several = std::ranges::any_of(
        picked.folders, [](const ItemsIn& items) { return !items.folder.empty(); });
    if (moving_ && same_folder && !several) {
        if (!picked.folders.empty()) {
            result_.placed = std::move(picked.folders.front().names);  // already there
        }
        return finished();
    }
    const std::optional<struct stat> from = folder_status_of(
        picked.folders.empty() ? r.source : r.source / picked.folders.front().folder);
    copying_ = !moving_ || r.force_copy || !from || from->st_dev != to->st_dev;
    const std::string mount_type = mount_type_of(mounts_, to->st_dev);
    rclone_ = mount_type == "fuse.rclone";
    windows_names_ = copying_ && windows_names(mount_type);
    if (rclone_ && moving_ && copying_) {
        result_.refused =
            core::trf("Cannot move into {}, an rclone mount: copy instead", r.destination.string());
        return finished();
    }
    const bool onto_device = copies_only(to->st_dev);
    onto_copies_only_ = onto_device;
    if (moving_ && (onto_device || (from && copies_only(from->st_dev)))) {
        result_.refused = copy_instead(onto_device ? r.destination : r.source);
        return finished();
    }
    // Moved off rclone, the items could only go back as a move into it.
    const bool off_rclone = from && mount_type_of(mounts_, from->st_dev) == "fuse.rclone";
    result_.no_undo = copying_ && (rclone_ || onto_device || (moving_ && off_rclone));

    std::vector<Group> groups;
    for (const ItemsIn& items : picked.folders) {
        const auto in = [&items](const std::filesystem::path& source) {
            return items.folder.empty() ? source : source / items.folder;
        };
        const std::filesystem::path folder = in(r.source);
        item_folders_.push_back(in(source_dir));
        std::error_code unread;
        const std::vector<std::string> listing = names_in(folder, unread);
        if (sidecars_unknown(unread)) {
            error(items.folder.empty() ? r.source.string() : items.folder, unread);
            for (const std::string& name : items.names) {
                const std::string item_where =
                    items.folder.empty() ? name : std::format("{}/{}", items.folder, name);
                const auto other = r.new_names.find(name);
                record_failed(item_where,
                              r.destination / (other != r.new_names.end() ? other->second : name));
            }
            continue;
        }
        const bool here = is_target(item_folders_.back());
        for (Group& group :
             group(folder, r.destination, items.names, listing, items.folder, false, here)) {
            group.folder = items.folder;
            group.here = here;
            groups.push_back(std::move(group));
        }
    }
    // Those inside the destination first: a folder merged there could replace them.
    std::ranges::stable_partition(groups, [&](const Group& group) {
        const std::filesystem::path folder = group.in(source_dir);
        return folder != target_dir &&
               std::ranges::mismatch(target_dir, folder).in1 == target_dir.end();
    });

    around_.clear();
    for (std::filesystem::path folder = target_dir;; folder = folder.parent_path()) {
        if (const std::optional<struct stat> info = folder_status_of(folder)) {
            around_.push_back(*info);
        }
        if (!folder.has_relative_path()) {
            break;
        }
    }
    for (const Group& group : groups) {
        if (!S_ISDIR(group.info.st_mode)) {
            continue;
        }
        const std::filesystem::path folder = group.in(source_dir) / group.name;
        const auto [end, rest] = std::ranges::mismatch(folder, target_dir);
        if (end == folder.end() || is_around(group.info)) {
            result_.refused = moving_ ? core::trf("Cannot move {} into itself", group.name)
                                      : core::trf("Cannot copy {} into itself", group.name);
            return finished();
        }
    }
    source_dir_ = source_dir;
    folders_.emplace(source_dir, picked.disk);
    if (moving_ && copying_) {
        // The mount points under the folder, once: nearly always none, and nothing more to do.
        // The folder's own mount does not count: moving out of a disk is what a move does.
        read_mounts();
    }
    if (moving_ && copying_ && !mount_points_.empty()) {
        // Between disks a move copies, then removes: never what another disk has mounted here.
        for (const Group& group : groups) {
            if (cancelled()) {
                return finished();
            }
            if (group.here) {
                continue;
            }
            std::vector<std::filesystem::path> paths{group.in(source_dir) / group.name};
            for (const std::string& sidecar : group.sidecars) {
                paths.push_back(group.in(source_dir) / sidecar);
            }
            for (const std::filesystem::path& path : paths) {
                const std::optional<Mounted> mounted = mount_within(path);
                if (!mounted) {
                    continue;
                }
                if (path != paths.front()) {
                    result_.refused = core::trf(
                        "“{}” cannot be moved to another disk: a disk is mounted at its sidecar "
                        "“{}”. Unmount it first.",
                        group.name, path.filename().string());
                } else if (mounted->point == path) {
                    result_.refused = core::trf(
                        "“{}” cannot be moved to another disk: a disk is mounted there. Unmount "
                        "it first.",
                        group.name);
                } else {
                    result_.refused = core::trf(
                        "“{}” cannot be moved to another disk: a disk is mounted in it ({}). "
                        "Unmount it first.",
                        group.name, mounted->point.string());
                }
                return finished();
            }
        }
    }

    progress_.preparing = true;
    report();
    for (const Group& group : groups) {
        if (moving_ && group.here) {
            continue;
        }
        if (copying_) {
            count(group.in(r.source) / group.name);
            for (const std::string& sidecar : group.sidecars) {
                count(group.in(r.source) / sidecar);
            }
        } else {
            progress_.files_total += 1 + group.sidecars.size();
        }
    }
    progress_.preparing = false;
    if (cancelled()) {
        return finished();
    }
    if (copying_) {
        struct statvfs space{};
        if (statvfs(r.destination.c_str(), &space) == 0) {
            result_.refused =
                space_refusal({.blocks = static_cast<std::uint64_t>(space.f_blocks),
                               .available = static_cast<std::uint64_t>(space.f_bavail),
                               .fragment_size = static_cast<std::uint64_t>(space.f_frsize)},
                              progress_.bytes_total);
            if (!result_.refused.empty()) {
                return finished();
            }
        }
    }
    report();

    const std::vector<Outcome> outcomes = place_all(r.source, r.destination, groups, "", false);
    for (std::size_t index = 0; index < groups.size(); ++index) {
        const Outcome& outcome = outcomes[index];
        if (moving_ && groups[index].here) {
            result_.placed.push_back(groups[index].name);
        }
        if (outcome.name) {
            result_.placed.push_back(*outcome.name);
        }
        if (request_.kept.empty() && (outcome.name || (moving_ && groups[index].here))) {
            const std::filesystem::path folder = groups[index].in(r.source);
            settle(folder / groups[index].name);
            for (const std::string& sidecar : groups[index].sidecars) {
                if (r.undo && gone_(folder / sidecar)) {
                    settle(folder / sidecar);
                }
            }
        }
        if (outcome.merged) {
            result_.items.insert(result_.items.end(), outcome.made.begin(), outcome.made.end());
        } else if (outcome.name && !outcome.replaced) {
            result_.items.push_back({.from = groups[index].in(r.source) / groups[index].name,
                                     .to = r.destination / *outcome.name});
        }
    }
    if (!cancelled_) {
        for (const std::vector<const KeptFile*>& files : left_) {
            bring_back_alone(files);
        }
    }
    give_names_back();
    if (moving_ && !cancelled_ && !r.prune_to.empty()) {
        std::vector<std::string> placed_folders;
        for (std::size_t index = 0; index < groups.size(); ++index) {
            if (outcomes[index].name && !groups[index].folder.empty()) {
                placed_folders.push_back(groups[index].folder);
            }
        }
        if (!placed_folders.empty()) {
            prune_empty_sources(std::move(placed_folders));
        }
    }
    {
        const std::scoped_lock lock{state_};
        progress_.current.clear();
        report_locked();
    }
    return finished();
}

void Engine::prune_empty_sources(std::vector<std::string> placed_folders) {
    if (!folders_) {
        return;
    }
    const std::filesystem::path stop =
        normalize_path(request_.prune_to).lexically_relative(normalize_path(request_.source));
    if (stop.empty() || stop == "." || stop.is_absolute() || *stop.begin() == "..") {
        return;
    }
    std::ranges::sort(placed_folders, std::greater<>{}, &std::string::size);
    std::unordered_set<std::string> seen;
    for (const std::string& folder : placed_folders) {
        if (!seen.insert(folder).second) {
            continue;
        }
        std::filesystem::path cur = normalize_path(folder);
        if (std::ranges::mismatch(stop, cur).in1 != stop.end()) {
            continue;
        }
        for (;;) {
            const std::string parent = cur.parent_path().string();
            const std::string leaf = cur.filename().string();
            std::error_code ec;
            const int dir = parent.empty() ? folders_->at("", ec) : folders_->open(parent, ec);
            const Fd close_dir{parent.empty() ? -1 : dir};
            if (dir < 0 || unlinkat(dir, leaf.c_str(), AT_REMOVEDIR) != 0 || cur == stop) {
                break;
            }
            cur = cur.parent_path();
        }
    }
}

void Engine::give_names_back() {
    if (request_.give_back.empty()) {
        return;
    }
    Arrivals placed;
    for (std::vector<PlacedItem>* const list : {&result_.items, &also_placed_}) {
        for (PlacedItem& item : *list) {
            placed.emplace(item.from.native(), &item);
        }
    }
    // The deepest folders first: a folder's own name may change too.
    std::map<std::string_view, std::vector<const ChangedName*>, std::greater<>> folders;
    for (const ChangedName& name : request_.give_back) {
        folders[std::string_view{name.path}.substr(0, name.path.rfind('/'))].push_back(&name);
    }
    for (const auto& [folder, names] : folders) {
        give_names_in(folder, names, placed);
    }
}

void Engine::give_names_in(std::string_view source, const std::vector<const ChangedName*>& changed,
                           const Arrivals& placed) {
    // One entry: the name it has here (empty: it is not here), the one to give, and its item when
    // it was placed by itself, in a merged folder.
    struct Name {
        std::string now;
        std::string old;
        std::string source;  // empty: it follows its photo, unrecorded
        PlacedItem* item{nullptr};
    };

    std::filesystem::path folder;
    std::string_view above = source;
    auto within = placed.find(above);
    for (std::size_t slash = above.rfind('/');
         within == placed.end() && slash != std::string_view::npos; slash = above.rfind('/')) {
        above = above.substr(0, slash);
        within = placed.find(above);
    }
    const bool whole = within != placed.end();
    if (whole) {
        folder = within->second->to.string() + std::string{source.substr(above.size())};
    }
    std::vector<Name> names;
    std::vector<std::string> olds;
    for (const ChangedName* const each : changed) {
        Name name{.now = {}, .old = each->name, .source = each->path};
        if (whole) {
            name.now = each->path.substr(source.size() + 1);
        } else if (const auto it = placed.find(each->path); it != placed.end()) {
            name.now = it->second->to.filename().string();
            name.item = it->second;
            folder = it->second->to.parent_path();
        }
        olds.push_back(each->name);
        names.push_back(std::move(name));
    }
    std::error_code unread;
    const Fd at{folder.empty() ? -1 : open_below(request_.destination, folder, unread)};
    struct stat before{};
    std::vector<std::string> listing;
    if (at.get() >= 0 && fstat(at.get(), &before) == 0) {
        listing = names_at(at.get(), unread);
    }
    if (listing.empty() || unread) {
        result_.not_given_back += static_cast<std::size_t>(std::ranges::count_if(
            names, [&unread](const Name& name) { return unread || taken(name.source); }));
        return;
    }
    // What did not come along.
    std::vector<std::string> left;
    if (const Fd from{open(std::string{source}.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
        from.get() >= 0) {
        std::error_code ignored;
        left = names_at(from.get(), ignored);
    }

    const SidecarIndex by_old{olds};
    const SidecarIndex by_now{listing};
    const SidecarIndex by_left{left};
    const std::unordered_set<std::string_view> here{listing.begin(), listing.end()};
    std::unordered_set<std::string> attached;  // to a photo that is here
    for (const std::string& name : listing) {
        for (std::string& sidecar : by_now.of(name)) {
            attached.insert(std::move(sidecar));
        }
    }
    std::unordered_map<std::string, std::size_t> of_old;
    std::unordered_map<std::string, std::size_t> of_now;
    for (std::size_t i = 0; i < names.size(); ++i) {
        of_old.emplace(names[i].old, i);
        if (!here.contains(names[i].now)) {
            names[i].now.clear();
        } else {
            of_now.emplace(names[i].now, i);
        }
    }
    // A sidecar that was in a merged folder before stays as it is.
    std::unordered_set<std::string> came_along;
    if (!whole) {
        for (const PlacedItem& item : also_placed_) {
            if (item.to.parent_path() == folder) {
                came_along.insert(item.to.filename().string());
            }
        }
    }

    // Still under the changed name: here, at the source, or here since an earlier undo.
    const auto changed_still = [&](const Name& name) {
        return !name.now.empty() || taken(name.source) ||
               here.contains(std::string_view{name.source}.substr(source.size() + 1));
    };
    // All of unit, its photo first, or none.
    const auto give = [&](std::vector<Name>& unit) {
        if (unit.front().now.empty()) {
            return false;
        }
        // A sidecar that stays as it is belongs to the name its photo has now.
        if (!by_left.of(unit.front().source.substr(source.size() + 1)).empty()) {
            return false;
        }
        for (const Name& name : unit) {
            if (name.now.empty() && changed_still(name)) {
                return false;
            }
        }
        std::erase_if(unit, [](const Name& name) { return name.now.empty(); });
        for (std::size_t i = 0; i < unit.size(); ++i) {
            if (place_new_at(at.get(), unit[i].now.c_str(), at.get(), unit[i].old.c_str())) {
                while (i-- > 0) {
                    static_cast<void>(
                        place_new_at(at.get(), unit[i].old.c_str(), at.get(), unit[i].now.c_str()));
                }
                return false;
            }
        }
        for (const Name& name : unit) {
            if (name.item != nullptr) {
                name.item->to = folder / name.old;
            }
        }
        return true;
    };
    std::vector<bool> handled(names.size());
    for (const bool sidecars : {false, true}) {  // photos first
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (handled[i] || names[i].old.ends_with(".xmp") != sidecars) {
                continue;
            }
            std::vector<Name> unit;
            const auto add = [&](std::size_t index) {
                if (!handled[index]) {
                    handled[index] = true;
                    unit.push_back(names[index]);
                }
            };
            add(i);
            for (const std::string& sidecar : by_old.of(names[i].old)) {
                add(of_old.at(sidecar));
            }
            const std::vector<std::string> following =
                names[i].now.empty() ? std::vector<std::string>{} : by_now.of(names[i].now);
            for (const std::string& sidecar : following) {
                if (const auto it = of_now.find(sidecar); it != of_now.end()) {
                    add(it->second);
                } else if (whole || came_along.contains(sidecar)) {
                    unit.push_back({.now = sidecar,
                                    .old = sidecar_name(sidecar, names[i].now, names[i].old),
                                    .source = {}});
                }
            }
            const auto wanted = static_cast<std::size_t>(
                std::ranges::count_if(unit, [&changed_still](const Name& name) {
                    return !name.source.empty() && changed_still(name);
                }));
            // A sidecar left over belongs to a photo that keeps its name.
            const bool given = !(sidecars && attached.contains(names[i].now)) && give(unit);
            result_.not_given_back += given ? 0 : wanted;
        }
    }
    const std::array<timespec, 2> times{before.st_atim, before.st_mtim};
    futimens(at.get(), times.data());  // the folder keeps its date
}

}  // namespace

std::string human_size(std::uint64_t bytes) {
    constexpr std::array<std::string_view, 5> units{"bytes", "kB", "MB", "GB", "TB"};
    auto value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1000.0 && unit + 1 < units.size()) {
        value /= 1000.0;
        ++unit;
    }
    return unit == 0 ? core::trnf("{} byte", "{} bytes", bytes, bytes)
                     : std::format("{:.1f} {}", value, units.at(unit));
}

std::string free_name(const std::filesystem::path& directory, const std::string& name, bool folder,
                      const std::vector<std::string>& sidecars) {
    for (int number = 2;; ++number) {
        std::string candidate = numbered(name, folder, number);
        bool free = !taken(directory / candidate);
        for (const std::string& sidecar : sidecars) {
            free = free && !taken(directory / sidecar_name(sidecar, name, candidate));
        }
        if (free) {
            return candidate;
        }
    }
}

bool synced_whole_type(std::uint64_t magic, std::string_view mount_type) noexcept {
    switch (magic) {
        case MSDOS_SUPER_MAGIC:
        case EXFAT_SUPER_MAGIC:
        case kNtfsMagic:
        case kNtfs3Magic:
            return true;
        case FUSE_SUPER_MAGIC:
            return mount_type == "fuseblk";
        default:
            return false;
    }
}

std::string finish_aside(int dir, const std::string& name, const std::string& hidden,
                         const struct stat& seen) {
    const std::optional<struct stat> now = fresh_status_of(dir, hidden.c_str());
    const bool same = now && same_aside(seen, *now);
    if (same && (unlinkat(dir, hidden.c_str(), 0) == 0 || errno == ENOENT)) {
        return {};
    }
    std::string problem =
        now && !same ? std::string{core::tr("changed while being copied")} : last_error().message();

    constexpr int tries = 10'000;
    std::error_code restored = place_new_at(dir, hidden.c_str(), dir, name.c_str());
    for (int number = 2; restored == std::errc::file_exists && number <= tries; ++number) {
        restored = place_new_at(dir, hidden.c_str(), dir, numbered(name, false, number).c_str());
    }
    if (restored) {
        return stranded_error(problem, hidden, name);
    }
    return problem;
}

std::string space_refusal(DiskSpace space, std::uint64_t needed) {
    if (space.blocks == 0) {
        return {};
    }
    const std::uint64_t free =
        space.fragment_size != 0 && space.available > UINT64_MAX / space.fragment_size
            ? UINT64_MAX
            : space.available * space.fragment_size;
    if (needed == UINT64_MAX || needed > free) {
        return core::trf("Not enough space: {} needed, {} free", human_size(needed),
                         human_size(free));
    }
    return {};
}

TransferResult run_transfer(const TransferRequest& request, const core::CancelToken& token,
                            const TransferCallbacks& callbacks) {
    return Engine{request, token, callbacks}.run();
}

std::vector<TransferRequest> retry_requests(const TransferRequest& original,
                                            const std::vector<PlacedItem>& failed) {
    if (failed.empty() ||
        (original.kind != TransferKind::copy && original.kind != TransferKind::move) ||
        original.undo || original.from_archive || !original.kept.empty()) {
        return {};
    }
    const std::filesystem::path norm_source = normalize_path(original.source);
    std::unordered_set<std::string> roots;
    if (original.kind == TransferKind::move) {
        if (!original.prune_to.empty()) {
            roots.insert(normalize_path(original.prune_to).native());
        }
        std::error_code ignored;
        const std::filesystem::path target_dir =
            std::filesystem::weakly_canonical(original.destination, ignored);
        const std::optional<struct stat> to = folder_status_of(original.destination);
        std::unordered_map<std::string, bool> target_folders;
        const auto is_target = [&](const std::filesystem::path& folder) {
            const auto [it, added] = target_folders.try_emplace(folder.native(), false);
            if (added) {
                const std::filesystem::path resolved =
                    std::filesystem::weakly_canonical(folder, ignored);
                const std::optional<struct stat> info = folder_status_of(folder);
                it->second = resolved == target_dir || (to && info && same_inode(*info, *to));
            }
            return it->second;
        };
        for (const std::string& name : original.names) {
            if (const std::filesystem::path rel = normalize_path(name);
                !rel.empty() && rel != "." && !rel.is_absolute() && *rel.begin() != "..") {
                const std::filesystem::path full = normalize_path(norm_source / rel);
                if (!is_target(full.parent_path())) {
                    roots.insert(full.native());
                }
            }
        }
    }
    TransferRequest base = original;
    base.names.clear();
    base.new_names.clear();
    base.give_back.clear();
    base.batch.reset();
    base.make_destination = false;
    base.prune_to.clear();
    base.skip_taken_sidecars = true;

    std::vector<TransferRequest> requests;
    std::vector<std::unordered_map<std::string, std::string>> target_names;
    std::map<std::pair<std::filesystem::path, std::filesystem::path>, std::vector<std::size_t>>
        by_key;
    std::unordered_map<std::string, std::filesystem::path> prune_of;
    for (const PlacedItem& item : failed) {
        const std::filesystem::path norm_from = normalize_path(item.from);
        const std::filesystem::path rel = norm_from.lexically_relative(norm_source);
        const std::string from_name = norm_from.filename().string();
        const std::string to_name = item.to.filename().string();
        if (rel.empty() || rel == "." || rel.is_absolute() || *rel.begin() == ".." ||
            from_name.empty() || to_name.empty()) {
            continue;
        }
        const std::filesystem::path dst = item.to.parent_path();
        std::filesystem::path prune;
        if (!roots.empty()) {
            const std::filesystem::path src_parent = norm_from.parent_path();
            const auto [it, added] = prune_of.try_emplace(src_parent.native());
            if (added) {
                for (std::filesystem::path cur = src_parent;;) {
                    if (roots.contains(cur.native())) {
                        it->second = cur;
                    }
                    std::filesystem::path parent = cur.parent_path();
                    if (parent == cur) {
                        break;
                    }
                    cur = std::move(parent);
                }
            }
            prune = it->second;
        }
        std::vector<std::size_t>& slots = by_key[{dst, prune}];
        std::size_t slot = requests.size();
        for (const std::size_t candidate : slots) {
            const auto existing = target_names[candidate].find(from_name);
            if (existing == target_names[candidate].end() || existing->second == to_name) {
                slot = candidate;
                break;
            }
        }
        if (slot == requests.size()) {
            TransferRequest& req = requests.emplace_back(base);
            req.destination = dst;
            req.prune_to = std::move(prune);
            target_names.emplace_back();
            slots.push_back(slot);
        }
        TransferRequest& req = requests[slot];
        req.names.push_back(rel.string());
        target_names[slot].insert_or_assign(from_name, to_name);
        if (to_name != from_name) {
            req.new_names.insert_or_assign(from_name, to_name);
        }
    }
    return requests;
}

}  // namespace nordend::fs
