#include "nordend/fs/directory_watcher.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "nordend/core/log.hpp"

namespace nordend::fs {
namespace {

constexpr std::uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                     IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF |
                                     IN_ONLYDIR | IN_EXCL_UNLINK;
constexpr std::size_t kMaxEarlyEventsPerWatch = 256;

void append_early_event(std::vector<DirectoryEvent>& queued, const DirectoryEvent& event) {
    if (event.kind == DirectoryEvent::Kind::directory_gone) {
        queued = {event};
        return;
    }
    if (queued.size() == 1 && (queued.front().kind == DirectoryEvent::Kind::overflow ||
                               queued.front().kind == DirectoryEvent::Kind::directory_gone)) {
        return;
    }
    if (queued.size() >= kMaxEarlyEventsPerWatch) {
        queued = {{.kind = DirectoryEvent::Kind::overflow, .name = {}}};
        return;
    }
    queued.push_back(event);
}

struct Added {
    int descriptor{-1};
    std::error_code error;
};

// Without an inotify instance: what the watch would have said about the path (an archive is not
// a directory: the model opens it as one on ENOTDIR), then that nothing follows it.
std::error_code unfollowed(const std::filesystem::path& directory) {
    struct stat info{};
    if (::stat(directory.c_str(), &info) != 0) {
        return {errno, std::generic_category()};
    }
    if (!S_ISDIR(info.st_mode)) {
        return std::make_error_code(std::errc::not_a_directory);
    }
    if (::access(directory.c_str(), R_OK) != 0) {
        return {errno, std::generic_category()};
    }
    return std::make_error_code(std::errc::too_many_files_open);
}

}  // namespace

DirectoryWatcher::DirectoryWatcher(core::EventLoop& loop)
    : loop_{loop}, probes_{std::make_unique<ProbeLanes>(loop)} {
    start();
}

bool DirectoryWatcher::start() {
    fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd_ < 0) {
        // No instance left (fs.inotify.max_user_instances): folders are shown without following
        // their changes, rather than no window at all (issue #57). Said once; tried again at the
        // next watch.
        static std::atomic_flag said;
        if (!said.test_and_set()) {
            log::warn(
                "directory watcher: no inotify instance left ({}): folders are not followed "
                "live; raise fs.inotify.max_user_instances",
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
    instance_ = std::make_shared<const Instance>(fd_);
    return true;
}

DirectoryWatcher::Instance::~Instance() { close(fd); }  // drops every watch

DirectoryWatcher::~DirectoryWatcher() {
    drop_preload();
    *alive_ = false;
    probes_.reset();
    if (fd_ >= 0) {
        loop_.remove(source_);
    }
}

DirectoryWatcher::WatchId DirectoryWatcher::watch(std::filesystem::path directory, Handler handler,
                                                  Ready ready, AfterAdd after_add) {
    if (fd_ < 0 && start()) {
        log::info("directory watcher: an inotify instance again, new folders are followed");
    }
    const WatchId id = next_id_++;
    pending_.emplace(id, Pending{.directory = std::move(directory),
                                 .handler = std::move(handler),
                                 .ready = std::move(ready),
                                 .after_add = std::move(after_add),
                                 .since = removals_count_});
    add(id);
    return id;
}

bool DirectoryWatcher::rebind(WatchId id, Handler handler, Ready ready) {
    if (const auto pending = pending_.find(id); pending != pending_.end()) {
        pending->second.handler = std::move(handler);
        pending->second.ready = std::move(ready);
        return true;
    }
    const auto it = descriptor_of_.find(id);
    if (it == descriptor_of_.end()) {
        return false;
    }
    auto& subscribers = by_descriptor_[it->second];
    for (Subscriber& subscriber : subscribers) {
        if (subscriber.id == id) {
            subscriber.handler = std::move(handler);
            return true;
        }
    }
    return false;
}

void DirectoryWatcher::set_preload(Preload preload) {
    drop_preload();
    preload_ = std::move(preload);
}

std::shared_ptr<void> DirectoryWatcher::take_preload(const std::filesystem::path& path) {
    if (!preload_ || preload_->path != path) {
        return nullptr;
    }
    std::shared_ptr<void> state = std::move(preload_->state);
    preload_.reset();
    return state;
}

void DirectoryWatcher::drop_preload() {
    if (!preload_) {
        return;
    }
    std::function<void()> cancel = std::move(preload_->cancel);
    preload_.reset();
    if (cancel) {
        cancel();
    }
}

void DirectoryWatcher::add(WatchId id) {
    Pending& pending = pending_.at(id);
    const std::filesystem::path& directory = pending.directory;
    AfterAdd after = std::exchange(pending.after_add, {});
    probes_->submit(
        directory,
        [instance = instance_, directory,
         after = std::move(after)](const core::CancelToken& token) {
            Added result;
            if (!instance) {
                result.error = unfollowed(directory);
            } else {
                result.descriptor = inotify_add_watch(instance->fd, directory.c_str(), kWatchMask);
                if (result.descriptor < 0) {
                    result.error = {errno, std::generic_category()};
                }
            }
            if (after && !token.cancelled()) {
                after(result.error);
            }
            return result;
        },
        [this, id, directory](const Added& result) {
            added(id, result.descriptor, result.error, directory);
        });
}

void DirectoryWatcher::added(WatchId id, int descriptor, std::error_code error,
                             const std::filesystem::path& directory) {
    if (descriptor >= 0 && fd_ >= 0) {
        // Drain queued kernel events before registering so stale IN_MOVE_SELF lands in early.
        on_readable();
    }
    const auto it = pending_.find(id);
    if (it == pending_.end()) {
        if (descriptor >= 0 && !by_descriptor_.contains(descriptor)) {
            const bool awaited = std::ranges::any_of(
                pending_, [&](const auto& item) { return item.second.directory == directory; });
            if (awaited) {
                spared_[descriptor] = directory;
            } else if (!spared_.contains(descriptor)) {
                remove(descriptor);  // unwatched meanwhile
            }
        }
        release_spared();
        forget_removals();
        return;
    }
    Pending& pending = it->second;
    const bool unmounted = descriptor >= 0 && std::ranges::contains(pending.unmounted, descriptor);
    // Re-add by path when our wd was removed meanwhile or saw directory_gone (replaced folder or
    // stale IN_MOVE_SELF on a shared wd); retried emits overflow to reload.
    const bool removed_meanwhile =
        descriptor >= 0 && std::ranges::any_of(removals_, [&](const auto& removal) {
            return removal.first > pending.since && removal.second == descriptor;
        });
    const auto queued = descriptor >= 0 ? pending.early.find(descriptor) : pending.early.end();
    const bool gone_meanwhile = queued != pending.early.end() && !queued->second.empty() &&
                                queued->second.front().kind == DirectoryEvent::Kind::directory_gone;
    if (!unmounted && (removed_meanwhile || gone_meanwhile)) {
        if (gone_meanwhile && !removed_meanwhile && !by_descriptor_.contains(descriptor)) {
            spared_.erase(descriptor);
            remove(descriptor);
        }
        pending.early.clear();
        pending.unmounted.clear();
        pending.since = removals_count_;
        pending.retried = true;
        add(id);
        forget_removals();
        return;
    }
    Pending done = std::move(pending);
    pending_.erase(it);
    std::vector<DirectoryEvent> early;
    if (descriptor >= 0) {
        by_descriptor_[descriptor].push_back({.id = id, .handler = std::move(done.handler)});
        descriptor_of_[id] = descriptor;
        if (unmounted) {
            early = {{.kind = DirectoryEvent::Kind::directory_gone, .name = {}}};
        } else if (done.overflow || done.retried) {
            early = {{.kind = DirectoryEvent::Kind::overflow, .name = {}}};
        } else if (const auto found = done.early.find(descriptor); found != done.early.end()) {
            early = std::move(found->second);
        }
    }
    release_spared();
    forget_removals();
    if (done.ready) {
        done.ready(error);
    }
    if (!early.empty() && descriptor_of_.contains(id)) {
        const auto subs = by_descriptor_.find(descriptor);
        if (subs != by_descriptor_.end()) {
            for (const Subscriber& subscriber : subs->second) {
                if (subscriber.id == id) {
                    const Handler handler = subscriber.handler;
                    handler(early);
                    break;
                }
            }
        }
    }
}

void DirectoryWatcher::remove(int descriptor) {
    inotify_rm_watch(fd_, descriptor);  // may fail if the kernel dropped it already: fine
    if (!pending_.empty()) {
        removals_.emplace_back(++removals_count_, descriptor);
    }
}

void DirectoryWatcher::release_spared() {
    std::erase_if(spared_, [this](const auto& entry) {
        const auto& [descriptor, directory] = entry;
        if (by_descriptor_.contains(descriptor)) {
            return true;
        }
        const bool still_pending = std::ranges::any_of(
            pending_, [&](const auto& item) { return item.second.directory == directory; });
        if (still_pending) {
            return false;
        }
        remove(descriptor);
        return true;
    });
}

void DirectoryWatcher::forget_removals() {
    if (pending_.empty()) {
        removals_.clear();
        return;
    }
    std::uint64_t oldest = removals_count_;
    for (const auto& [id, pending] : pending_) {
        oldest = std::min(oldest, pending.since);
    }
    std::erase_if(removals_, [oldest](const auto& removal) { return removal.first <= oldest; });
}

void DirectoryWatcher::unwatch(WatchId id) {
    if (pending_.erase(id) > 0) {
        release_spared();
        forget_removals();
        return;
    }
    const auto it = descriptor_of_.find(id);
    if (it == descriptor_of_.end()) {
        return;
    }
    const int descriptor = it->second;
    descriptor_of_.erase(it);
    auto& subscribers = by_descriptor_[descriptor];
    std::erase_if(subscribers, [id](const Subscriber& s) { return s.id == id; });
    if (subscribers.empty()) {
        by_descriptor_.erase(descriptor);
        remove(descriptor);
    }
}

void DirectoryWatcher::on_readable() {
    std::unordered_map<int, std::vector<DirectoryEvent>> batches;
    std::vector<int> order;  // descriptors in first-event order
    bool overflow = false;
    alignas(inotify_event) std::array<char, 16384> buffer{};
    for (;;) {
        const ssize_t length = read(fd_, buffer.data(), buffer.size());
        if (length <= 0) {
            if (length < 0 && errno != EAGAIN && errno != EINTR) {
                log::warn("directory watcher: read failed: {}",
                          std::error_code{errno, std::generic_category()}.message());
            }
            break;
        }
        for (std::size_t offset = 0; std::cmp_less(offset, length);) {
            inotify_event event{};
            std::memcpy(&event, buffer.data() + offset, sizeof event);
            const char* name_bytes = buffer.data() + offset + sizeof event;
            offset += sizeof event + event.len;

            if ((event.mask & IN_Q_OVERFLOW) != 0U) {
                overflow = true;
                continue;
            }
            using Kind = DirectoryEvent::Kind;
            const bool unmounted = (event.mask & IN_UNMOUNT) != 0U;
            Kind kind{};
            if ((event.mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) != 0U) {
                kind = Kind::directory_gone;
            } else if ((event.mask & IN_CREATE) != 0U) {
                kind = Kind::created;
            } else if ((event.mask & IN_DELETE) != 0U) {
                kind = Kind::deleted;
            } else if ((event.mask & IN_MOVED_FROM) != 0U) {
                kind = Kind::moved_from;
            } else if ((event.mask & IN_MOVED_TO) != 0U) {
                kind = Kind::moved_to;
            } else if ((event.mask & (IN_CLOSE_WRITE | IN_ATTRIB)) != 0U) {
                kind = Kind::changed;
            } else {
                continue;  // IN_IGNORED and anything else
            }
            DirectoryEvent item{.kind = kind,
                                .name = event.len > 0 ? std::string{name_bytes} : std::string{},
                                .cookie = event.cookie};
            for (auto& [id, pending] : pending_) {
                if (unmounted) {
                    pending.unmounted.push_back(event.wd);
                } else {
                    append_early_event(pending.early[event.wd], item);
                }
            }
            if (!by_descriptor_.contains(event.wd)) {
                continue;  // pending or unwatched meanwhile
            }
            if (!batches.contains(event.wd)) {
                order.push_back(event.wd);
            }
            batches[event.wd].push_back(std::move(item));
        }
    }
    if (overflow) {
        log::warn("directory watcher: inotify queue overflow, directories will be re-read");
        for (auto& [id, pending] : pending_) {
            pending.overflow = true;
            pending.early.clear();
        }
        for (const auto& [descriptor, subscribers] : by_descriptor_) {
            if (!batches.contains(descriptor)) {
                order.push_back(descriptor);
            }
            batches[descriptor].push_back({.kind = DirectoryEvent::Kind::overflow, .name = {}});
        }
    }
    for (const int descriptor : order) {
        // Copy: a handler may unwatch (itself or others) while we iterate.
        const auto it = by_descriptor_.find(descriptor);
        if (it == by_descriptor_.end()) {
            continue;
        }
        const std::vector<Subscriber> subscribers = it->second;
        for (const Subscriber& subscriber : subscribers) {
            if (descriptor_of_.contains(subscriber.id)) {
                subscriber.handler(batches[descriptor]);
            }
        }
    }
}

}  // namespace nordend::fs
