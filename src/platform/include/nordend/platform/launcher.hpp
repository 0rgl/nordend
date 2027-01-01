#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/probe_lanes.hpp"

namespace nordend::platform {

// Minimum ARG_MAX assumed when sysconf(_SC_ARG_MAX) returns -1 or less (Linux guarantees 128 KiB).
inline constexpr std::size_t kFallbackArgvBudget = std::size_t{128} << 10U;

// Linux MAX_ARG_STRLEN: execve() rejects any single argv or envp string at or above 128 KiB.
inline constexpr std::size_t kMaxSingleArgBytes = std::size_t{128} << 10U;

struct ArgvUsage {
    std::size_t bytes{0};
    bool oversized{false};
};

// Total argv + envp budget for portal calls: half of max(sysconf(_SC_ARG_MAX),
// kFallbackArgvBudget).
[[nodiscard]] std::size_t argv_budget() noexcept;

// Kernel execve() argument limit from RLIMIT_STACK minus 16 KiB of headroom, so plan_open()
// splits launches only when execve() would reject a single run.
[[nodiscard]] std::size_t open_argv_budget() noexcept;

// Total execve() byte footprint of argv and env (strings + NULs + pointers + two null pointers).
[[nodiscard]] std::size_t argv_bytes(const std::vector<std::string>& argv,
                                     const std::vector<std::string>& env) noexcept;

// True when argv and env fit within budget and no single string reaches kMaxSingleArgBytes.
[[nodiscard]] bool argv_fits(const std::vector<std::string>& argv,
                             const std::vector<std::string>& env,
                             std::size_t budget = argv_budget()) noexcept;

// Measures argv with the child environment Launcher builds (environ with extra_env applied).
[[nodiscard]] ArgvUsage measure_spawn(const std::vector<std::string>& argv,
                                      const std::vector<std::string>& extra_env = {}) noexcept;

// Starts programs detached from Nordend and reports when they end, without threads or zombies.
//
// A child runs in a session of its own, with the default signal mask and dispositions (Nordend
// blocks SIGINT and SIGTERM for its signalfd), stdin, stdout and stderr on /dev/null and no other
// inherited descriptor. Its pidfd sits in the event loop: when the child exits it is reaped there
// and on_exit learns how. Closing Nordend leaves the children running.
//
// Loop thread only.
class Launcher {
public:
    using Clock = std::chrono::steady_clock;

    // How a child ended: its exit status, or the signal that killed it; and how long it ran.
    struct Exit {
        int status{0};
        int signal{0};  // nonzero when killed by a signal
        Clock::duration lifetime{};
    };

    explicit Launcher(core::EventLoop& loop);
    ~Launcher();

    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;
    Launcher(Launcher&&) = delete;
    Launcher& operator=(Launcher&&) = delete;

    // Starts argv (argv[0] looked up in the PATH) in directory (empty: Nordend's), with env added
    // to Nordend's environment ("NAME=value", replacing a variable of the same name). An error
    // when the program cannot be started (not found, not executable); on_exit is then not called.
    std::error_code spawn(const std::vector<std::string>& argv,
                          const std::filesystem::path& directory, std::span<const std::string> env,
                          std::function<void(Exit)> on_exit);

    // The same, run on a per-mount thread so a dead network share never stalls the loop thread.
    // Mounts are chosen after following symbolic links (as ProbeLanes does), never lexically:
    // - when directory is empty, spawn runs on argv[0]'s resolved mount thread (or "/" when
    //   argv[0] has no '/');
    // - otherwise spawn runs on directory's resolved mount thread, except when directory is on a
    //   fixed local mount and argv[0] is a path (contains '/') that resolves through fixed local
    //   mounts onto a risky mount (network, non-block FUSE, autofs, or removable media under
    //   /run/media/ or /media/), in which case spawn is forwarded to that risky mount's thread
    //   without touching it from the directory's thread.
    // on_started(error) runs on the loop thread once the child started (empty error) or failed;
    // on_exit follows when it ends, never after an error. Neither runs after ~Launcher().
    void spawn(fs::ProbeLanes& lanes, std::vector<std::string> argv,
               std::filesystem::path directory, std::span<const std::string> env,
               std::function<void(std::error_code)> on_started, std::function<void(Exit)> on_exit);

    // Cancels queued spawns that have not started yet (on_started is skipped; any child that
    // already started is still watched and reaped).
    void cancel_starting();

    // Children started and not yet reaped (tests).
    [[nodiscard]] std::size_t running() const noexcept { return children_.size(); }

    // Children being started off the loop thread (tests).
    [[nodiscard]] std::size_t starting() const noexcept { return starting_.size(); }

private:
    struct Child {
        int pidfd{-1};
        core::EventLoop::SourceId source{0};
        Clock::time_point started;
        std::function<void(Exit)> on_exit;
    };

    struct Pending {
        core::CancelToken cancel;  // checked right before core::spawn; keeps done delivery alive
        core::CancelToken lane;    // cancelled only in ~Launcher() so late pidfds still reach watch
    };

    void watch(int pidfd, Clock::time_point started, std::function<void(Exit)> on_exit);
    void reap(int pidfd);

    core::EventLoop& loop_;
    std::unordered_map<int, Child> children_;  // by pidfd
    std::unordered_map<std::uint64_t, Pending> starting_;
    std::uint64_t next_start_{1};
    // False once destroyed: spawns still on their way find out here and close their pidfd.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform
