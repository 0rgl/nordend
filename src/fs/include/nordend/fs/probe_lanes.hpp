#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"

namespace nordend::fs {

// Looks at paths off the loop thread, one thread for each mount: a network share that stopped
// answering stalls only the looks into it, never those into other disks. A path through a link
// (~/NAS to /mnt/nas) is followed on its mount's thread, by readlink alone, up to where it leaves
// that mount; the look then goes on the thread of the mount it reached, behind what is already
// there, so looks come back in order on one mount unless one went through such a link. A mount's
// thread starts
// with its first look and ends after kIdle without one. done() runs on the loop thread, as with
// core::WorkerPool, and not after cancellation or once the lanes are gone.
//
// The destructor does not wait: a thread stuck on a dead mount is left behind and delivers
// nothing. Must not outlive the loop; submit() and the destructor run on the loop thread.
class ProbeLanes {
public:
    static constexpr std::chrono::seconds kIdle{30};

    // mountinfo: the mount table, read again when the kernel says it changed.
    explicit ProbeLanes(core::EventLoop& loop,
                        std::filesystem::path mountinfo = "/proc/self/mountinfo",
                        std::chrono::milliseconds idle = kIdle);
    ~ProbeLanes();

    [[nodiscard]] std::size_t lane_count() const noexcept { return lanes_.size(); }

    ProbeLanes(const ProbeLanes&) = delete;
    ProbeLanes& operator=(const ProbeLanes&) = delete;
    ProbeLanes(ProbeLanes&&) = delete;
    ProbeLanes& operator=(ProbeLanes&&) = delete;

    // work(token) on the thread of the mount path leads to.
    template <class Work, class Done>
    core::CancelToken submit(const std::filesystem::path& path, Work work, Done done) {
        return submit(path, {}, std::move(work), std::move(done));
    }

    // work(token) on the resolved mount thread of path, unless program_path (an absolute path)
    // resolves through fixed local mounts onto a risky mount (network, non-block FUSE, autofs, or
    // removable media under /run/media/ or /media/) while path is on a fixed local mount: then
    // work(token) is forwarded to that risky mount's thread without calling readlink on it.
    template <class Work, class Done>
    core::CancelToken submit(const std::filesystem::path& path,
                             const std::filesystem::path& program_path, Work work, Done done) {
        core::CancelToken token;
        enqueue(Job{
            .path = path,
            .done = {},
            .rest = {},
            .program_fallback = program_path,
            .token = token,
            .mounts = mounts(),
            .forwards = 0,
            .run =
                [token, alive = alive_, &loop = loop_, work = std::move(work),
                 done = std::move(done)](Lane& lane) mutable {
                    if (token.cancelled()) {
                        return;
                    }
                    auto value = work(token);
                    const std::scoped_lock lock{lane.mutex};
                    if (lane.stopping) {
                        return;  // the lanes and maybe the loop are gone
                    }
                    loop.post(
                        [token, alive, done = std::move(done), value = std::move(value)]() mutable {
                            if (alive->load() && !token.cancelled()) {
                                done(std::move(value));
                            }
                        });
                },
        });
        return token;
    }

    // A path being followed: done has its links followed but for its last name, rest is still as
    // given.
    struct Resume {
        std::filesystem::path done;
        std::filesystem::path rest;
    };

    // Where a path leaves point's mount once the links on it are followed, by readlink alone and
    // only on that mount: from point when the path is below it by name, else from "/"; nothing
    // when it stays on it or is not absolute. mounts: the mount points, longest first.
    [[nodiscard]] static std::optional<Resume> leaves_mount(
        const Resume& at, const std::filesystem::path& point,
        const std::vector<std::filesystem::path>& mounts);
    [[nodiscard]] static Resume start(const std::filesystem::path& path,
                                      const std::filesystem::path& point);

private:
    struct Lane;

    struct MountTable {
        std::vector<std::filesystem::path> points;  // longest first
        std::vector<bool> risky;                    // parallel to points
        std::vector<bool> per_share;                // fuse.gvfsd-fuse, fuse.kio-fuse
    };

    using Mounts = std::shared_ptr<const MountTable>;

    [[nodiscard]] static std::filesystem::path lane_root_for(const MountTable& table,
                                                             const std::filesystem::path& path);
    [[nodiscard]] static std::optional<Resume> leaves_lane(const Resume& at,
                                                           const std::filesystem::path& lane_root,
                                                           const MountTable& table);

    struct Job {
        std::filesystem::path path;
        std::filesystem::path done;  // set once handed to another mount: where it goes on from
        std::filesystem::path rest;
        std::filesystem::path
            program_fallback;  // checked on fixed local lane: forwards if on risky mount
        core::CancelToken token;
        Mounts mounts;  // as when submitted
        int forwards;   // to another mount's thread, through links
        std::function<void(Lane&)> run;
    };

    struct Lane {
        std::filesystem::path point;
        std::chrono::milliseconds idle{kIdle};
        std::function<void(Job)> forward;  // to another mount's lane, on the loop thread
        std::function<void()> on_idle;     // removes an idle lane on the loop thread
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Job> jobs;
        bool running{false};   // a thread serves it
        bool stopping{false};  // the lanes are gone
    };

    [[nodiscard]] Mounts mounts();
    void enqueue(Job job);
    static void serve(const std::shared_ptr<Lane>& lane);

    core::EventLoop& loop_;
    std::filesystem::path mountinfo_;
    std::chrono::milliseconds idle_{kIdle};
    int mountinfo_fd_{-1};
    core::EventLoop::SourceId mountinfo_source_{0};
    bool mounts_read_{false};
    Mounts mounts_;                                                 // longest first
    std::unordered_map<std::string, std::shared_ptr<Lane>> lanes_;  // by mount point
    std::shared_ptr<std::atomic<bool>> alive_{std::make_shared<std::atomic<bool>>(true)};
};

}  // namespace nordend::fs
