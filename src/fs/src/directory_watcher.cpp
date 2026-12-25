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
    *alive_ = false;
    probes_.reset();
    if (fd_ >= 0) {
        loop_.remove(source_);
    }
}

DirectoryWatcher::WatchId DirectoryWatcher::watch(std::filesystem::path directory, Handler handler,
                                                  Ready ready) {
    if (fd_ < 0 && start()) {
        log::info("directory watcher: an inotify instance again, new folders are followed");
    }
    const WatchId id = next_id_++;
    pending_.emplace(id, Pending{.directory = std::move(directory),
                                 .handler = std::move(handler),
                                 .ready = std::move(ready),
                                 .since = removals_count_});
    add(id);
    return id;
}

void DirectoryWatcher::add(WatchId id) {
    const std::filesystem::path& directory = pending_.at(id).directory;
    probes_->submit(
        directory,
        [instance = instance_, directory](const core::CancelToken& /*token*/) {
            Added result;
            if (!instance) {
                result.error = unfollowed(directory);
                return result;
            }
            result.descriptor = inotify_add_watch(instance->fd, directory.c_str(), kWatchMask);
            if (result.descriptor < 0) {
                result.error = {errno, std::generic_category()};
            }
            return result;
        },
        [this, id](const Added& result) { added(id, result.descriptor, result.error); });
}

void DirectoryWatcher::added(WatchId id, int descriptor, std::error_code error) {
    const auto it = pending_.find(id);
    if (it == pending_.end()) {
        if (descriptor >= 0 && !by_descriptor_.contains(descriptor)) {
            remove(descriptor);  // unwatched meanwhile
        }
        forget_removals();
        return;
    }
    Pending& pending = it->second;
    // inotify gave it the descriptor of a watch on the same folder that was removed meanwhile:
    // the kernel has none now, so add it again (descriptors are not reused soon).
    if (descriptor >= 0 && std::ranges::any_of(removals_, [&](const auto& removal) {
            return removal.first > pending.since && removal.second == descriptor;
        })) {
        pending.since = removals_count_;
        add(id);
        forget_removals();
        return;
    }
    Pending done = std::move(pending);
    pending_.erase(it);
    if (descriptor >= 0) {
        by_descriptor_[descriptor].push_back({.id = id, .handler = std::move(done.handler)});
        descriptor_of_[id] = descriptor;
    }
    forget_removals();
    if (done.ready) {
        done.ready(error);
    }
}

void DirectoryWatcher::remove(int descriptor) {
    inotify_rm_watch(fd_, descriptor);  // may fail if the kernel dropped it already: fine
    if (!pending_.empty()) {
        removals_.emplace_back(++removals_count_, descriptor);
    }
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
            if (!by_descriptor_.contains(event.wd)) {
                continue;  // unwatched meanwhile
            }
            if (!batches.contains(event.wd)) {
                order.push_back(event.wd);
            }
            batches[event.wd].push_back(
                {.kind = kind,
                 .name = event.len > 0 ? std::string{name_bytes} : std::string{},
                 .cookie = event.cookie});
        }
    }
    if (overflow) {
        log::warn("directory watcher: inotify queue overflow, directories will be re-read");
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
