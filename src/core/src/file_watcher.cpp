#include "nordend/core/file_watcher.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/core/log.hpp"

namespace nordend::core {
namespace {

// Writes closed, renames into and out of the directory, deletions. IN_MODIFY is left out on
// purpose: it fires on every write() and after a truncation, before the content is complete.
constexpr std::uint32_t kEvents =
    IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_CREATE;

}  // namespace

// One inotify instance for a loop's watchers, and each directory's watch shared by the watchers of
// files in it: inotify_add_watch gives the same descriptor for a directory already watched, so
// each is counted, and removed with its last watcher. Used on the loop thread only; the registry
// of instances is shared by every loop, hence its mutex.
//
// One queue for all the directories watched: when it overflows, every watcher of the loop hears of
// it and reloads, not only those of the busy directory. Their handlers only read a file again.
class FileWatcher::Shared {
public:
    explicit Shared(EventLoop& loop) : loop_{loop} { start(); }

    ~Shared() {
        if (fd_ >= 0) {
            loop_.remove(source_);
            close(fd_);
        }
        const std::scoped_lock lock{registry_mutex()};
        registry().erase(&loop_);
    }

    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;
    Shared(Shared&&) = delete;
    Shared& operator=(Shared&&) = delete;

    // The one for loop, made when it has none (the registry only holds it weakly: it goes with
    // the loop's last watcher).
    static std::shared_ptr<Shared> of(EventLoop& loop) {
        {
            const std::scoped_lock lock{registry_mutex()};
            const auto it = registry().find(&loop);
            if (it != registry().end()) {
                if (std::shared_ptr<Shared> found = it->second.lock()) {
                    return found;
                }
            }
        }
        // Made outside the lock: a failed one must not leave an entry, and ~Shared takes the
        // lock. Not make_shared, whose single block the registry's weak_ptr would keep.
        std::shared_ptr<Shared> made{new Shared{loop}};
        const std::scoped_lock lock{registry_mutex()};
        registry()[&loop] = made;
        return made;
    }

    // Watches folder for watcher; its watch descriptor, or -1 without an instance.
    int add(const std::filesystem::path& folder, FileWatcher* watcher) {
        if (fd_ < 0 && start()) {
            log::info("file watcher: an inotify instance again, new watchers follow their files");
        }
        if (fd_ < 0) {
            // As a watch would: a folder that must exist and cannot be reached is an error.
            std::error_code error;
            if (!std::filesystem::is_directory(folder, error)) {
                throw std::system_error{
                    error ? error : std::make_error_code(std::errc::not_a_directory),
                    "inotify_add_watch " + folder.string()};
            }
            return -1;
        }
        // What is queued already belongs to the watchers there before: read and handed out now,
        // so that a watcher joining a directory's watch does not hear of older changes.
        on_readable();
        const int watch = inotify_add_watch(fd_, folder.c_str(), kEvents);
        if (watch < 0) {
            throw std::system_error{errno, std::generic_category(),
                                    "inotify_add_watch " + folder.string()};
        }
        watches_[watch].push_back(watcher);
        return watch;
    }

    void remove(int watch, FileWatcher* watcher) {
        const auto it = watches_.find(watch);
        if (it == watches_.end()) {
            return;  // dropped by the kernel already (its directory went)
        }
        std::erase(it->second, watcher);
        if (it->second.empty()) {
            inotify_rm_watch(fd_, watch);
            watches_.erase(it);
        }
    }

private:
    // The instance and its source; false without one.
    bool start() {
        fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd_ < 0) {
            // No instance left (fs.inotify.max_user_instances, 128 by default, shared by every
            // program of the user): Nordend runs without following its files (issue #57). Said
            // once; tried again at the next watcher.
            static std::atomic_flag said;
            if (!said.test_and_set()) {
                log::warn(
                    "file watcher: no inotify instance left ({}): config.toml, the colours "
                    "and the places are not followed while Nordend runs; raise "
                    "fs.inotify.max_user_instances",
                    std::strerror(errno));  // NOLINT(concurrency-mt-unsafe)
            }
            return false;
        }
        try {
            source_ = loop_.add_fd(fd_, POLLIN, [this](short /*revents*/) { on_readable(); });
        } catch (...) {
            close(fd_);
            fd_ = -1;
            throw;
        }
        return true;
    }

    static std::mutex& registry_mutex() {
        static std::mutex mutex;
        return mutex;
    }

    static std::map<EventLoop*, std::weak_ptr<Shared>>& registry() {
        static std::map<EventLoop*, std::weak_ptr<Shared>> instances;
        return instances;
    }

    void on_readable() {
        // Big enough for many events with names; aligned as inotify requires.
        alignas(inotify_event) std::array<char, 4096> buffer{};
        std::vector<FileWatcher*> touched;
        bool overflow = false;
        for (;;) {
            const ssize_t length = read(fd_, buffer.data(), buffer.size());
            if (length <= 0) {
                if (length < 0 && errno != EAGAIN && errno != EINTR) {
                    log::warn("file watcher: read failed: {}", std::strerror(errno));  // NOLINT
                }
                break;
            }
            for (std::size_t offset = 0; std::cmp_less(offset, length);) {
                inotify_event event{};
                std::memcpy(&event, buffer.data() + offset, sizeof event);
                const char* name = buffer.data() + offset + sizeof event;
                offset += sizeof event + event.len;
                // On a queue overflow events were lost: assume every file changed.
                if ((event.mask & IN_Q_OVERFLOW) != 0U) {
                    overflow = true;
                    continue;
                }
                const auto it = watches_.find(event.wd);
                if (it == watches_.end()) {
                    continue;
                }
                if ((event.mask & IN_IGNORED) != 0U) {
                    // The kernel may give the number to another directory later: let go of it.
                    for (FileWatcher* watcher : it->second) {
                        const std::string_view first =
                            watcher->names_.empty() ? std::string_view{"(none)"}
                                                    : std::string_view{watcher->names_.front()};
                        log::warn("file watcher: directory of {} gone, changes no longer followed",
                                  first);
                        watcher->watch_ = -1;
                    }
                    watches_.erase(it);
                    continue;
                }
                if (event.len == 0) {
                    continue;
                }
                for (FileWatcher* watcher : it->second) {
                    if (std::ranges::find(watcher->names_, name) != watcher->names_.end()) {
                        touched.push_back(watcher);
                    }
                }
            }
        }
        if (overflow) {
            touched.clear();
            for (const auto& [watch, watchers] : watches_) {
                touched.insert(touched.end(), watchers.begin(), watchers.end());
            }
        }
        // changed() only starts a timer: no watcher is added or removed meanwhile.
        for (FileWatcher* watcher : touched) {
            watcher->changed();
        }
    }

    EventLoop& loop_;
    int fd_{-1};
    EventLoop::SourceId source_{0};
    std::map<int, std::vector<FileWatcher*>> watches_;  // watch descriptor: its watchers
};

FileWatcher::FileWatcher(EventLoop& loop, const std::filesystem::path& file, Handler handler,
                         std::chrono::milliseconds settle, Directory directory)
    : FileWatcher{loop,
                  file.parent_path(),
                  std::vector<std::string>{file.filename().string()},
                  std::move(handler),
                  settle,
                  directory} {}

FileWatcher::FileWatcher(EventLoop& loop, const std::filesystem::path& folder,
                         std::vector<std::string> names, Handler handler,
                         std::chrono::milliseconds settle, Directory directory)
    : loop_{loop}, names_{std::move(names)}, handler_{std::move(handler)}, settle_{settle} {
    std::erase_if(names_, [](const std::string& name) { return name.empty(); });
    if (names_.empty()) {
        return;
    }
    shared_ = Shared::of(loop);
    const std::filesystem::path watched = folder.empty() ? std::filesystem::path{"."} : folder;
    if (directory == Directory::create) {
        std::error_code error;
        std::filesystem::create_directories(watched, error);
    }
    watch_ = shared_->add(watched, this);
}

FileWatcher::~FileWatcher() {
    loop_.remove(timer_);
    if (shared_) {
        shared_->remove(watch_, this);
    }
}

void FileWatcher::changed() {
    if (settle_ <= std::chrono::milliseconds{0}) {
        handler_();
        return;
    }
    last_event_ = Clock::now();
    if (timer_ != 0) {
        return;  // lazy re-arm: on_timer() extends when last_event_ moved
    }
    arm(settle_);
}

void FileWatcher::arm(std::chrono::milliseconds wait) {
    const std::chrono::milliseconds clamped = std::max(wait, std::chrono::milliseconds{1});
    timer_ = loop_.add_timer(clamped, std::chrono::milliseconds{0}, [this] { on_timer(); });
}

void FileWatcher::on_timer() {
    timer_ = 0;
    const Clock::time_point now = Clock::now();
    const Clock::time_point due = last_event_ + settle_;
    if (now < due) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(due - now);
        arm(std::clamp(remaining, std::chrono::milliseconds{1},
                       std::max(settle_, std::chrono::milliseconds{1})));
        return;
    }
    handler_();
}

ConfigWatcher::ConfigWatcher(EventLoop& loop, std::filesystem::path config_path, Handler handler,
                             std::chrono::milliseconds settle)
    : loop_{loop},
      config_path_{std::move(config_path)},
      overlay_path_{settings_overlay_path(config_path_)},
      handler_{std::move(handler)},
      settle_{settle} {
    if (config_path_.empty() || !config_path_.has_filename()) {
        return;
    }
    const std::string config_name = config_path_.filename().string();
    if (config_name == "." || config_name == "..") {
        return;
    }
    const std::filesystem::path parent = config_path_.parent_path();
    main_dir_ = parent.empty() ? std::filesystem::path{"."} : parent;
    std::vector<std::string> watched;
    watched.push_back(config_name);
    if (!overlay_path_.empty() && overlay_path_.filename() != config_path_.filename()) {
        watched.push_back(overlay_path_.filename().string());
    }
    // Zero settle on the inner watchers so events flow straight into ConfigWatcher's single lazy
    // re-arm timer (coalescing symlink + target events without extra timerfd syscalls).
    main_watcher_ = std::make_unique<FileWatcher>(
        loop_, main_dir_, std::move(watched), [this] { on_event(); }, std::chrono::milliseconds{0});
    sync_symlink_targets();
}

ConfigWatcher::~ConfigWatcher() { loop_.remove(timer_); }

void ConfigWatcher::on_event() {
    last_event_ = Clock::now();
    if (timer_ != 0) {
        return;
    }
    arm(settle_);
}

void ConfigWatcher::arm(std::chrono::milliseconds wait) {
    const std::chrono::milliseconds clamped = std::max(wait, std::chrono::milliseconds{1});
    timer_ = loop_.add_timer(clamped, std::chrono::milliseconds{0}, [this] { on_timer(); });
}

void ConfigWatcher::on_timer() {
    timer_ = 0;
    const Clock::time_point now = Clock::now();
    const Clock::time_point due = last_event_ + settle_;
    if (now < due) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(due - now);
        arm(std::clamp(remaining, std::chrono::milliseconds{1},
                       std::max(settle_, std::chrono::milliseconds{1})));
        return;
    }
    // Refresh target watches before calling handler_(), which may destroy this ConfigWatcher.
    sync_symlink_targets();
    handler_();
}

void ConfigWatcher::sync_symlink_targets() {
    std::error_code main_err;
    const std::filesystem::path canonical_main = std::filesystem::canonical(main_dir_, main_err);
    const std::filesystem::path effective_main = main_err ? main_dir_ : canonical_main;

    std::map<std::filesystem::path, std::vector<std::string>> wanted;
    const auto inspect = [&](const std::filesystem::path& path) {
        if (path.empty()) {
            return;
        }
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0 || !S_ISLNK(info.st_mode)) {
            return;
        }
        std::error_code error;
        const std::filesystem::path target = std::filesystem::canonical(path, error);
        if (error || !target.has_filename()) {
            return;
        }
        const std::filesystem::path target_dir = target.parent_path();
        if (target_dir.empty() || target_dir == effective_main) {
            return;
        }
        std::vector<std::string>& names = wanted[target_dir];
        const std::string filename = target.filename().string();
        if (std::ranges::find(names, filename) == names.end()) {
            names.push_back(filename);
        }
    };

    inspect(config_path_);
    if (!overlay_path_.empty() && overlay_path_ != config_path_) {
        inspect(overlay_path_);
    }
    for (auto& [dir, names] : wanted) {
        std::ranges::sort(names);
    }
    const bool all_active =
        target_watchers_.size() == target_specs_.size() &&
        std::ranges::all_of(target_watchers_,
                            [](const std::unique_ptr<FileWatcher>& w) { return w->watching(); });
    if (wanted == target_specs_ && all_active) {
        return;
    }
    target_watchers_.clear();
    target_specs_.clear();
    for (const auto& [dir, names] : wanted) {
        try {
            auto watcher = std::make_unique<FileWatcher>(
                loop_, dir, names, [this] { on_event(); }, std::chrono::milliseconds{0},
                FileWatcher::Directory::existing);
            if (watcher->watching()) {
                target_specs_.emplace(dir, names);
            }
            target_watchers_.push_back(std::move(watcher));
        } catch (const std::system_error& error) {
            log::warn("config: cannot watch symlink target directory {}: {}", dir.string(),
                      error.what());
        }
    }
}

}  // namespace nordend::core
