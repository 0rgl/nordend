#include "nordend/fs/directory.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/sort.hpp"

namespace nordend::fs {
namespace {

// Entries between cancellation checks.
constexpr std::size_t kCancelCheckInterval = 64;
// Four threads in all read 100,000 warm entries fastest; more only take CPU time.
constexpr std::size_t kMaxHelpers = 3;
// Chunks waiting for a worker before the reader fills one itself.
constexpr std::size_t kMaxWaitingChunks = 4;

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

enum class Details : std::uint8_t {
    read,
    gone,
    link,  // not followed, as asked: nothing is known of what it leads to
};

// Fills kind, size and time, each when the file system gave it.
Details stat_entry(int dir_fd, Entry& entry, bool follow) {
    struct statx info{};
    if (statx(dir_fd, entry.name.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, kStatxMask,
              &info) != 0) {
        // Kept with unknown kind on other errors (EACCES, ...).
        return errno == ENOENT ? Details::gone : Details::read;
    }
    if ((info.stx_mask & STATX_TYPE) != 0 && S_ISLNK(info.stx_mode)) {
        if (!follow) {
            return Details::link;
        }
        entry.is_link = true;
        struct statx target{};
        if (statx(dir_fd, entry.name.c_str(), AT_NO_AUTOMOUNT, kStatxMask, &target) != 0) {
            entry.kind = EntryKind::other;  // dangling
            if ((info.stx_mask & STATX_MTIME) != 0) {
                entry.modified_ns = nanoseconds(info.stx_mtime);
            }
            return Details::read;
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
    return Details::read;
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

// Everything about one entry. Unless it was read, only its name may be used.
Details complete_entry(int dir_fd, bool mount_root, const ReadOptions& options, Entry& entry,
                       bool follow) {
    if (const Details details = stat_entry(dir_fd, entry, follow); details != Details::read) {
        return details;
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
    return Details::read;
}

// The names in the folder that other file systems are mounted on, by the mount table alone.
std::unordered_set<std::string> mounted_in(int dir_fd, std::string_view mounts) {
    std::error_code error;
    const std::filesystem::path folder =
        std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(dir_fd), error);
    std::unordered_set<std::string> names;
    for (const std::filesystem::path& point : every_mount_point(mounts)) {
        if (point.parent_path() == folder) {
            names.insert(point.filename().string());
        }
    }
    return names;
}

// Hands chunks to idle workers. The reader fills those none has taken, so it never waits for a
// worker to be free, only for chunks being filled.
class SharedChunks {
public:
    using Fill = std::function<void(std::vector<Entry> chunk)>;

    SharedChunks(core::WorkerPool& pool, const core::CancelToken& token, Fill fill)
        : state_{std::make_shared<State>()} {
        state_->fill = std::move(fill);
        const std::size_t helpers = std::min(kMaxHelpers, pool.thread_count() / 2);
        for (std::size_t i = 0; i < helpers; ++i) {
            pool.assist(core::Priority::visible, token, [state = state_] {
                {
                    const std::scoped_lock lock{state->mutex};
                    state->joined = true;
                }
                while (fill_next(*state, true)) {
                }
            });
        }
    }

    // Fill refers to the reader's folder: no worker may be in it after this.
    ~SharedChunks() {
        std::unique_lock lock{state_->mutex};
        state_->waiting.clear();
        state_->closed = true;
        state_->changed.notify_all();
        state_->changed.wait(lock, [this] { return state_->filling == 0; });
    }

    SharedChunks(const SharedChunks&) = delete;
    SharedChunks& operator=(const SharedChunks&) = delete;
    SharedChunks(SharedChunks&&) = delete;
    SharedChunks& operator=(SharedChunks&&) = delete;

    void add(std::vector<Entry> chunk) {
        std::unique_lock lock{state_->mutex};
        if (!state_->joined) {
            lock.unlock();
            state_->fill(std::move(chunk));
            return;
        }
        state_->waiting.push_back(std::move(chunk));
        const bool enough = state_->waiting.size() > kMaxWaitingChunks;
        lock.unlock();
        state_->changed.notify_one();
        if (enough) {
            fill_next(*state_, false);
        }
    }

    void fill_rest() {
        while (fill_next(*state_, false)) {
        }
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::vector<Entry>> waiting;
        std::size_t filling{0};
        bool joined{false};  // a worker is there to take chunks
        bool closed{false};
        Fill fill;
    };

    // Counts a chunk as filled when it goes, also when filling it threw.
    struct Filling {
        explicit Filling(State& filled) : state{filled} {}

        ~Filling() {
            const std::scoped_lock lock{state.mutex};
            if (--state.filling == 0 && state.closed) {
                state.changed.notify_all();
            }
        }

        Filling(const Filling&) = delete;
        Filling& operator=(const Filling&) = delete;
        Filling(Filling&&) = delete;
        Filling& operator=(Filling&&) = delete;

        State& state;
    };

    // Fills the next chunk; false when there is none (with wait: and none will come).
    static bool fill_next(State& state, bool wait) {
        std::vector<Entry> chunk;
        {
            std::unique_lock lock{state.mutex};
            if (wait) {
                state.changed.wait(lock, [&] { return state.closed || !state.waiting.empty(); });
            }
            if (state.waiting.empty()) {
                return false;
            }
            chunk = std::move(state.waiting.front());
            state.waiting.pop_front();
            ++state.filling;
        }
        const Filling done{state};
        state.fill(std::move(chunk));
        return true;
    }

    std::shared_ptr<State> state_;
};

// Entries read and not taken by the loop thread yet. Merging a chunk goes through the whole list,
// so those that arrive while the loop is busy are merged as one, keeping sort order when sorted.
class Arrived {
public:
    explicit Arrived(std::optional<SortOrder> order = std::nullopt) : order_{order} {}

    // True when the loop has to be told: nothing was waiting for it.
    bool add(std::vector<Entry> chunk) {
        const std::scoped_lock lock{mutex_};
        if (entries_.empty()) {
            entries_ = std::move(chunk);
            return true;
        }
        const auto middle = static_cast<std::ptrdiff_t>(entries_.size());
        entries_.insert(entries_.end(), std::make_move_iterator(chunk.begin()),
                        std::make_move_iterator(chunk.end()));
        if (order_) {
            std::ranges::inplace_merge(entries_, entries_.begin() + middle, *order_);
        }
        return false;
    }

    std::vector<Entry> take() {
        const std::scoped_lock lock{mutex_};
        return std::exchange(entries_, {});
    }

private:
    std::mutex mutex_;
    std::optional<SortOrder> order_;
    std::vector<Entry> entries_;
};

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
    const std::optional<SortOrder>& order = options.sort_order;
    std::atomic<std::size_t> count{0};
    const auto deliver = [&](std::vector<Entry> chunk) {
        if (!chunk.empty() && !token.cancelled()) {
            count += chunk.size();
            on_chunk(std::move(chunk));
        }
    };
    // Links and mount points may lead to a share that does not answer. Shared chunks leave them to
    // this thread, so such a share never holds more than one worker.
    std::unordered_set<std::string> mounted;
    std::mutex left_mutex;
    std::vector<std::string> left;
    const auto fill = [&](std::vector<Entry> chunk) {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < chunk.size(); ++i) {
            if (i % kCancelCheckInterval == 0 && token.cancelled()) {
                return;
            }
            const Details details =
                mounted.contains(chunk[i].name)
                    ? Details::link
                    : complete_entry(dir_fd, mount_root, options, chunk[i], false);
            if (details == Details::link) {
                const std::scoped_lock lock{left_mutex};
                left.push_back(std::move(chunk[i].name));
            } else if (details == Details::read) {
                if (kept != i) {
                    chunk[kept] = std::move(chunk[i]);
                }
                ++kept;
            }
        }
        chunk.resize(kept);
        if (chunk.empty() || token.cancelled()) {
            return;
        }
        if (order) {
            std::ranges::sort(chunk, *order);
        }
        deliver(std::move(chunk));
    };
    std::optional<SharedChunks> shared;
    std::size_t chunk_size = std::max<std::size_t>(options.first_chunk, 1);
    std::vector<Entry> chunk;
    chunk.reserve(chunk_size);
    // True when that filled a chunk and handed it over. Alone, the details are read right after the
    // name: FUSE stops sending them with the names when nothing asks, and then each file is a
    // request of its own.
    const auto add = [&](std::string name) {
        chunk.push_back({.name = std::move(name)});
        if (!shared &&
            complete_entry(dir_fd, mount_root, options, chunk.back(), true) != Details::read) {
            chunk.pop_back();
            return false;
        }
        if (chunk.size() < chunk_size) {
            return false;
        }
        if (shared) {
            shared->add(std::exchange(chunk, {}));
        } else {
            std::vector<Entry> ready = std::exchange(chunk, {});
            if (order) {
                std::ranges::sort(ready, *order);
            }
            deliver(std::move(ready));
        }
        chunk_size = std::min(chunk_size * 2, std::max(options.max_chunk, chunk_size));
        chunk.reserve(chunk_size);
        return true;
    };
    bool may_share = options.pool != nullptr;
    std::size_t seen = 0;
    bool first = true;
    const auto started = std::chrono::steady_clock::now();
    while (!token.cancelled()) {
        errno = 0;
        const dirent* item = readdir(dir.get());
        if (item == nullptr) {
            if (errno != 0) {
                result.error = {errno, std::generic_category()};
            }
            break;
        }
        if (std::exchange(first, false)) {
            result.cut_short = static_cast<bool>(cut_listing(started, path));
        }
        const std::string_view name{static_cast<const char*>(item->d_name)};
        if (name == "." || name == "..") {
            continue;
        }
        ++seen;
        if (add(std::string{name}) && may_share && seen >= options.share_after) {
            may_share = false;
            if (options.storage(path) == StorageKind::solid_state) {
                mounted = mounted_in(dir_fd, mounts);
                shared.emplace(*options.pool, token, fill);
            }
        }
    }
    if (shared) {
        shared->add(std::exchange(chunk, {}));
        shared->fill_rest();
        shared.reset();
        for (std::string& name : left) {
            if (token.cancelled()) {
                break;
            }
            add(std::move(name));
        }
    }
    if (!chunk.empty() && !token.cancelled()) {
        if (order) {
            std::ranges::sort(chunk, *order);
        }
        deliver(std::move(chunk));
    }
    result.count = count;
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
        if (complete_entry(dir_fd, mount_root, options, entry, true) == Details::read) {
            result[i] = std::move(entry);
        }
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

bool load_directory(const core::WorkerPool::Handle& pool, core::CancelToken token,
                    std::filesystem::path path,
                    std::function<void(std::vector<Entry> chunk)> on_chunk,
                    std::function<void(const ReadResult& result)> on_done, ReadOptions options) {
    return pool.post_streaming(
        core::Priority::visible, std::move(token),
        [path = std::move(path), options = std::move(options)](
            const core::CancelToken& cancel, auto& emit, core::WorkerPool& live_pool) {
            ReadOptions opts = options;
            opts.pool = &live_pool;
            const auto arrived = std::make_shared<Arrived>(opts.sort_order);
            return read_directory(path, cancel, opts, [&](std::vector<Entry> chunk) {
                if (arrived->add(std::move(chunk))) {
                    emit(arrived);
                }
            });
        },
        [on_chunk = std::move(on_chunk)](const std::shared_ptr<Arrived>& arrived) {
            on_chunk(arrived->take());
        },
        [on_done = std::move(on_done)](const ReadResult& result) { on_done(result); });
}

core::CancelToken load_directory(core::WorkerPool& pool, std::filesystem::path path,
                                 std::function<void(std::vector<Entry> chunk)> on_chunk,
                                 std::function<void(const ReadResult& result)> on_done,
                                 ReadOptions options) {
    core::CancelToken token;
    static_cast<void>(load_directory(pool.handle(), token, std::move(path), std::move(on_chunk),
                                     std::move(on_done), std::move(options)));
    return token;
}

}  // namespace nordend::fs
