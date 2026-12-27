#include "nordend/fs/probe_lanes.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>

#include "nordend/core/log.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::fs {

ProbeLanes::ProbeLanes(core::EventLoop& loop, std::filesystem::path mountinfo,
                       std::chrono::milliseconds idle)
    : loop_{loop},
      mountinfo_{std::move(mountinfo)},
      idle_{idle},
      // The mount table signals a mount or an unmount as a priority event (proc(5)).
      mountinfo_fd_{open(mountinfo_.c_str(), O_RDONLY | O_CLOEXEC)} {
    if (mountinfo_fd_ >= 0) {
        mountinfo_source_ = loop_.add_fd(mountinfo_fd_, POLLPRI,
                                         [this](short /*revents*/) { mounts_read_ = false; });
    } else {
        log::warn("probes: cannot open {}: {}: every path looked at on one thread",
                  mountinfo_.string(), std::strerror(errno));  // NOLINT(concurrency-mt-unsafe)
    }
}

ProbeLanes::~ProbeLanes() {
    alive_->store(false);
    for (const auto& [point, lane] : lanes_) {
        const std::scoped_lock lock{lane->mutex};
        lane->stopping = true;
        lane->jobs.clear();
        lane->wake.notify_all();
    }
    if (mountinfo_fd_ >= 0) {
        loop_.remove(mountinfo_source_);
        close(mountinfo_fd_);
    }
}

namespace {

constexpr int kMostForwards = 8;  // links leading from mount to mount and back
constexpr int kMostLinks = 40;    // as the kernel's ELOOP

std::optional<std::size_t> longest_holding_index(const std::vector<std::filesystem::path>& mounts,
                                                 const std::filesystem::path& path) {
    const std::filesystem::path normal = path.lexically_normal();
    for (std::size_t i = 0; i < mounts.size(); ++i) {
        const std::filesystem::path inside = normal.lexically_relative(mounts.at(i));
        if (!inside.empty() && *inside.begin() != "..") {
            return i;
        }
    }
    return std::nullopt;
}

std::filesystem::path longest_holding(const std::vector<std::filesystem::path>& mounts,
                                      const std::filesystem::path& path) {
    const std::optional<std::size_t> index = longest_holding_index(mounts, path);
    return index ? mounts.at(*index) : std::filesystem::path{"/"};
}

bool is_removable_mount_point(const std::filesystem::path& point) {
    const std::string& native = point.native();
    return native.starts_with("/run/media/") || native.starts_with("/media/");
}

bool is_risky_mount(const std::filesystem::path& point, std::string_view type) {
    return is_remote_mount_type(type) || type == "autofs" || is_removable_mount_point(point);
}

bool is_per_share_mount(std::string_view type) {
    return type == "fuse.gvfsd-fuse" || type == "fuse.kio-fuse";
}

bool is_risky_path(const std::vector<std::filesystem::path>& points, const std::vector<bool>& risky,
                   const std::filesystem::path& path) {
    const std::optional<std::size_t> index = longest_holding_index(points, path);
    return index.has_value() && risky.at(*index);
}

// Walks links from at by readlink alone, stopping before calling readlink on the first component
// where stop(next) holds.
template <class Stop>
std::optional<ProbeLanes::Resume> walk_links(const ProbeLanes::Resume& at, const Stop& stop) {
    if (!at.done.is_absolute()) {
        return std::nullopt;
    }
    std::deque<std::filesystem::path> rest{at.rest.begin(), at.rest.end()};
    std::filesystem::path done = at.done;
    if (done.has_filename()) {
        // Where another lane left off: that name is read here, on the mount it is on.
        rest.push_front(done.filename());
        done = done.parent_path();
    }
    std::array<char, 4096> target{};
    for (int links = 0; !rest.empty();) {
        const std::filesystem::path part = std::move(rest.front());
        rest.pop_front();
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            done = done.parent_path();
            continue;
        }
        std::filesystem::path next = done / part;
        if (stop(next)) {
            std::filesystem::path left;
            for (const std::filesystem::path& piece : rest) {
                left /= piece;
            }
            return ProbeLanes::Resume{
                .done = std::move(next),
                .rest = std::move(left),
            };
        }
        const ssize_t length = readlink(next.c_str(), target.data(), target.size());
        if (length < 0 || static_cast<std::size_t>(length) >= target.size() ||
            ++links > kMostLinks) {
            done = std::move(next);
            continue;
        }
        const std::filesystem::path to{
            std::string_view{target.data(), static_cast<std::size_t>(length)}};
        const std::filesystem::path inside = to.relative_path();
        rest.insert(rest.begin(), inside.begin(), inside.end());
        if (to.is_absolute()) {
            done = to.root_path();
        }
    }
    return std::nullopt;
}

// Follows symlinks in path only while on fixed local mounts; stops before calling readlink on the
// first component that lands on a risky mount, or returns nullopt if path stays on fixed mounts.
std::optional<ProbeLanes::Resume> risky_mount_for(const std::filesystem::path& path,
                                                  const std::vector<std::filesystem::path>& points,
                                                  const std::vector<bool>& risky) {
    return walk_links(
        {.done = path.root_path(), .rest = path.relative_path()},
        [&](const std::filesystem::path& next) { return is_risky_path(points, risky, next); });
}

}  // namespace

ProbeLanes::Mounts ProbeLanes::mounts() {
    if ((!mounts_read_ && mountinfo_fd_ >= 0) || !mounts_) {
        std::vector<MountEntry> parsed = mountinfo_fd_ >= 0
                                             ? every_mount(read_proc_file(mountinfo_))
                                             : std::vector<MountEntry>{};

        // Keep the latest entry for any mount point (an upper mount hides a lower one, e.g. nfs4
        // mounted over an autofs trigger).
        struct MountFlags {
            bool risky{false};
            bool per_share{false};
        };

        std::unordered_map<std::string, MountFlags> by_point;
        for (const MountEntry& entry : parsed) {
            by_point[entry.point.native()] = {.risky = is_risky_mount(entry.point, entry.type),
                                              .per_share = is_per_share_mount(entry.type)};
        }
        std::vector<std::pair<std::filesystem::path, MountFlags>> ordered;
        ordered.reserve(by_point.size());
        for (const auto& [point, flags] : by_point) {
            ordered.emplace_back(std::filesystem::path{point}, flags);
        }
        std::ranges::sort(ordered, std::ranges::greater{},
                          [](const auto& item) { return item.first.native().size(); });
        auto table = std::make_shared<MountTable>();
        table->points.reserve(ordered.size());
        table->risky.reserve(ordered.size());
        table->per_share.reserve(ordered.size());
        for (auto& [point, flags] : ordered) {
            table->points.push_back(std::move(point));
            table->risky.push_back(flags.risky);
            table->per_share.push_back(flags.per_share);
        }
        mounts_ = std::move(table);
        mounts_read_ = true;
    }
    return mounts_;
}

ProbeLanes::Resume ProbeLanes::start(const std::filesystem::path& path,
                                     const std::filesystem::path& point) {
    // The folders down to a mount point are those mountinfo names, no links: only below it is
    // anything followed. A ".." is left to the walk, which goes up from what a link leads to.
    const bool plain =
        std::ranges::none_of(path, [](const std::filesystem::path& part) { return part == ".."; });
    const std::filesystem::path below = path.lexically_relative(point);
    if (plain && point.is_absolute() && !below.empty() && *below.begin() != "..") {
        return {.done = point, .rest = below == "." ? std::filesystem::path{} : below};
    }
    return {.done = path.root_path(), .rest = path.relative_path()};
}

std::filesystem::path ProbeLanes::lane_root_for(const MountTable& table,
                                                const std::filesystem::path& path) {
    const std::optional<std::size_t> index = longest_holding_index(table.points, path);
    if (!index) {
        return std::filesystem::path{"/"};
    }
    const std::filesystem::path& point = table.points.at(*index);
    if (!table.per_share.at(*index)) {
        return point;
    }
    const std::filesystem::path inside = path.lexically_normal().lexically_relative(point);
    if (inside.empty() || inside == ".") {
        return point;
    }
    const std::filesystem::path first = *inside.begin();
    if (first.empty() || first == "." || first == "..") {
        return point;
    }
    return point / first;
}

std::optional<ProbeLanes::Resume> ProbeLanes::leaves_lane(const Resume& at,
                                                          const std::filesystem::path& lane_root,
                                                          const MountTable& table) {
    return walk_links(at, [&](const std::filesystem::path& next) {
        return lane_root_for(table, next) != lane_root;
    });
}

std::optional<ProbeLanes::Resume> ProbeLanes::leaves_mount(
    const Resume& at, const std::filesystem::path& point,
    const std::vector<std::filesystem::path>& mounts) {
    return walk_links(at, [&](const std::filesystem::path& next) {
        return longest_holding(mounts, next) != point;
    });
}

void ProbeLanes::enqueue(Job job) {
    const std::filesystem::path point =
        lane_root_for(*job.mounts, job.done.empty() ? job.path : job.done);
    std::shared_ptr<Lane>& lane = lanes_[point.native()];
    if (!lane) {
        lane = std::make_shared<Lane>();
        lane->point = point;
        lane->idle = idle_;
        lane->forward = [this, alive = alive_, &loop = loop_](Job moved) {
            loop.post([this, alive, moved = std::move(moved)]() mutable {
                if (alive->load()) {
                    enqueue(std::move(moved));
                }
            });
        };
        lane->on_idle = [this, alive = alive_, &loop = loop_, key = point.native(),
                         weak = std::weak_ptr<Lane>{lane}] {
            loop.post([this, alive, key, weak] {
                if (!alive->load()) {
                    return;
                }
                const auto it = lanes_.find(key);
                if (it == lanes_.end()) {
                    return;
                }
                const std::shared_ptr<Lane> target = weak.lock();
                if (!target || it->second != target) {
                    return;
                }
                bool idle = false;
                {
                    const std::scoped_lock lock{target->mutex};
                    idle = !target->running && target->jobs.empty();
                }
                if (idle) {
                    lanes_.erase(it);
                }
            });
        };
    }
    const std::scoped_lock lock{lane->mutex};
    lane->jobs.push_back(std::move(job));
    if (lane->running) {
        lane->wake.notify_one();
        return;
    }
    try {
        // Detached: a look stuck in the kernel must not hold the window when it closes.
        std::thread{[lane] { serve(lane); }}.detach();
        lane->running = true;
    } catch (const std::system_error& error) {
        // No thread left (stuck ones on dead mounts count): the job waits for the next look here.
        log::warn("probes: no thread for {}: {}", point.string(), error.what());
    }
}

void ProbeLanes::serve(const std::shared_ptr<Lane>& lane) {
    std::unique_lock lock{lane->mutex};
    while (lane->wake.wait_for(lock, lane->idle, [&] {
        return lane->stopping || !lane->jobs.empty();
    }) && !lane->stopping) {
        Job job = std::move(lane->jobs.front());
        lane->jobs.pop_front();
        lock.unlock();
        if (job.token.cancelled()) {
            job.run = nullptr;  // what it holds goes on this thread
            lock.lock();
            continue;
        }
        const Resume at = job.done.empty() ? start(job.path, lane->point)
                                           : Resume{.done = job.done, .rest = job.rest};
        if (std::optional<Resume> elsewhere = job.forwards < kMostForwards
                                                  ? leaves_lane(at, lane->point, *job.mounts)
                                                  : std::nullopt) {
            job.done = std::move(elsewhere->done);
            job.rest = std::move(elsewhere->rest);
            ++job.forwards;
            lock.lock();
            if (!lane->stopping) {
                lane->forward(std::move(job));  // posted: the lanes live while this holds
            }
            continue;
        }
        if (!job.program_fallback.empty() && job.forwards < kMostForwards &&
            !is_risky_path(job.mounts->points, job.mounts->risky, lane->point)) {
            if (std::optional<Resume> risky =
                    risky_mount_for(job.program_fallback, job.mounts->points, job.mounts->risky)) {
                job.done = std::move(risky->done);
                job.rest = std::move(risky->rest);
                job.program_fallback.clear();
                ++job.forwards;
                lock.lock();
                if (!lane->stopping) {
                    lane->forward(std::move(job));
                }
                continue;
            }
            job.program_fallback.clear();
        }
        job.run(*lane);
        job.run = nullptr;  // what it holds goes on this thread, before the next wait
        lock.lock();
    }
    lane->running = false;
    if (!lane->stopping && lane->on_idle) {
        lane->on_idle();
    }
}

}  // namespace nordend::fs
