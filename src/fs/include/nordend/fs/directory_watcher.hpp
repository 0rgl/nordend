#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/probe_lanes.hpp"

namespace nordend::fs {

struct DirectoryEvent {
    enum class Kind : std::uint8_t {
        created,         // a name appeared (new file, link, directory)
        deleted,         // a name went away
        moved_from,      // renamed away; a moved_to with the same cookie may follow
        moved_to,        // renamed in; cookie pairs it with its moved_from
        changed,         // content written and closed, or metadata changed
        directory_gone,  // the watched directory was deleted, moved or unmounted
        overflow,        // the kernel queue overflowed: events were lost, re-read everything
    };

    Kind kind;
    std::string name;  // inside the watched directory; empty for directory_gone and overflow
    std::uint32_t cookie{0};
};

// Watches directories through one inotify instance shared by all of them (the kernel limits
// instances per user, and Miller columns open several directories). Events reach each
// directory's handler on the loop thread, in kernel order, one batch per read. Paths are looked
// at on a thread of their mount's (ProbeLanes), so a dead network share stalls only the folders
// on it, never the window or other disks.
//
// Must not outlive the loop. Not copyable or movable: the loop callback keeps a pointer to it.
class DirectoryWatcher {
public:
    using Handler = std::function<void(const std::vector<DirectoryEvent>& events)>;
    using WatchId = std::uint64_t;

    explicit DirectoryWatcher(core::EventLoop& loop);
    ~DirectoryWatcher();

    DirectoryWatcher(const DirectoryWatcher&) = delete;
    DirectoryWatcher& operator=(const DirectoryWatcher&) = delete;
    DirectoryWatcher(DirectoryWatcher&&) = delete;
    DirectoryWatcher& operator=(DirectoryWatcher&&) = delete;

    using Ready = std::function<void(std::error_code error)>;
    // Optional hook invoked on the probe lane thread immediately after inotify_add_watch returns.
    using AfterAdd = std::function<void(std::error_code error)>;

    // Starts watching a directory and returns its id at once; ready(error) follows on the loop
    // thread, the handler already in place when error is empty. Errors: ENOENT, EACCES, ENOTDIR,
    // ENOSPC when the per-user watch limit is reached, EMFILE when there was no inotify instance
    // left for this watcher (said once in the log). ready is not called after unwatch(id). The
    // same directory may be watched more than once.
    WatchId watch(std::filesystem::path directory, Handler handler, Ready ready = {},
                  AfterAdd after_add = {});

    // Replaces handler (and ready, if still pending) for an active or pending watch without
    // removing the kernel watch. Returns false if id is unknown.
    bool rebind(WatchId id, Handler handler, Ready ready = {});

    // An early directory read started before its DirectoryModel exists, keyed by path.
    struct Preload {
        std::filesystem::path path;
        std::shared_ptr<void> state;
        std::function<void()> cancel;
    };

    void set_preload(Preload preload);
    [[nodiscard]] std::shared_ptr<void> take_preload(const std::filesystem::path& path);
    void drop_preload();

    // Runs work(token) on the thread of path's mount and done(result) on the loop thread: any
    // other look at a path that may hang (whether a folder is still there).
    template <class Work, class Done>
    core::CancelToken probe(const std::filesystem::path& path, Work work, Done done) {
        return probes_->submit(path, std::move(work), std::move(done));
    }

    // Stops one watch; unknown ids are ignored. Safe from inside a handler.
    void unwatch(WatchId id);

    // Whether it has an inotify instance, so that its watches follow changes.
    [[nodiscard]] bool following() const noexcept { return fd_ >= 0; }

    // The per-mount threads shared with other callers that look at paths off the loop thread.
    [[nodiscard]] ProbeLanes& probes() noexcept { return *probes_; }

    // False once destroyed: a DirectoryModel destroyed later skips unwatch().
    [[nodiscard]] std::shared_ptr<const bool> alive() const noexcept { return alive_; }

private:
    struct Subscriber {
        WatchId id;
        Handler handler;
    };

    // The inotify descriptor, closed by its last holder: an add still running on a mount's thread
    // keeps it, so the number never names another file meanwhile.
    struct Instance {
        explicit Instance(int descriptor) : fd{descriptor} {}

        ~Instance();
        Instance(const Instance&) = delete;
        Instance& operator=(const Instance&) = delete;
        Instance(Instance&&) = delete;
        Instance& operator=(Instance&&) = delete;
        int fd;
    };

    struct Pending {
        std::filesystem::path directory;
        Handler handler;
        Ready ready;
        AfterAdd after_add;
        std::uint64_t since;  // removals_count_ when its add was sent
        // Events read after this watch's add() was sent, keyed by kernel watch descriptor.
        std::unordered_map<int, std::vector<DirectoryEvent>>
            early{};  // NOLINT(readability-redundant-member-init): GCC's
                      // -Wmissing-field-initializers
        // Descriptors that saw IN_UNMOUNT while pending (never retried by path).
        std::vector<int> unmounted{};  // NOLINT(readability-redundant-member-init)
        bool overflow{false};
        bool retried{false};
    };

    bool start();  // the inotify instance and its source; false without one
    void on_readable();
    void add(WatchId id);  // pending_[id]'s kernel watch, on its mount's thread
    void added(WatchId id, int descriptor, std::error_code error,
               const std::filesystem::path& directory);
    // Removes a kernel watch, noted while watches are being added: inotify gives an added watch
    // the descriptor of the same folder's, which may be the one removed.
    void remove(int descriptor);
    void release_spared();   // frees descriptors kept for pending watches that no longer wait
    void forget_removals();  // those no pending watch was sent before

    core::EventLoop& loop_;
    int fd_{-1};
    core::EventLoop::SourceId source_{0};
    WatchId next_id_{1};
    // Kernel watch descriptor -> its subscribers (inotify returns the same descriptor when one
    // directory is watched twice).
    std::unordered_map<int, std::vector<Subscriber>> by_descriptor_;
    std::unordered_map<WatchId, int> descriptor_of_;
    std::unordered_map<WatchId, Pending> pending_;
    // Watch descriptors kept alive for another pending watch on the same path.
    std::unordered_map<int, std::filesystem::path> spared_;
    std::vector<std::pair<std::uint64_t, int>> removals_;  // number, descriptor
    std::uint64_t removals_count_{0};
    std::shared_ptr<const Instance> instance_;  // fd_'s, null without one
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    std::unique_ptr<ProbeLanes> probes_;
    std::optional<Preload> preload_;
};

}  // namespace nordend::fs
