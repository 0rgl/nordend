#include "nordend/platform/launcher.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <poll.h>
#include <string_view>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#include "nordend/core/log.hpp"
#include "nordend/core/spawn.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): unistd.h hides it in C++

namespace nordend::platform {
namespace {

std::size_t add_saturated(std::size_t a, std::size_t b) noexcept {
    if (b > std::numeric_limits<std::size_t>::max() - a) {
        return std::numeric_limits<std::size_t>::max();
    }
    return a + b;
}

void account_entry(ArgvUsage& usage, std::string_view entry) noexcept {
    if (entry.size() >= kMaxSingleArgBytes) {
        usage.oversized = true;
    }
    const std::size_t item = add_saturated(entry.size(), 1 + sizeof(char*));
    usage.bytes = add_saturated(usage.bytes, item);
}

ArgvUsage measure_list(const std::vector<std::string>& list) noexcept {
    ArgvUsage usage{.bytes = sizeof(char*), .oversized = false};  // terminating nullptr
    for (const std::string& entry : list) {
        account_entry(usage, entry);
    }
    return usage;
}

// Nordend's environment with env's variables replacing or added to it.
std::vector<std::string> child_environment(std::span<const std::string> env) {
    const auto name_of = [](std::string_view variable) {
        return variable.substr(0, variable.find('='));
    };
    std::vector<std::string> out;
    for (char** variable = environ; variable != nullptr && *variable != nullptr; ++variable) {
        const std::string_view own{*variable};
        bool replaced = false;
        for (const std::string& added : env) {
            replaced = replaced || name_of(added) == name_of(own);
        }
        if (!replaced) {
            out.emplace_back(own);
        }
    }
    out.insert(out.end(), env.begin(), env.end());
    return out;
}

// A NULL-terminated array of pointers into strings, as exec wants it.
std::vector<char*> c_array(std::vector<std::string>& strings) {
    std::vector<char*> out;
    out.reserve(strings.size() + 1);
    for (std::string& string : strings) {
        out.push_back(string.data());
    }
    out.push_back(nullptr);
    return out;
}

// Closes a pidfd that never reached Launcher::watch (the launcher or the lanes went away first),
// reaping the child without blocking if it has already exited (a still-running child is left for
// the parent's eventual exit / subreaper).
struct OwnedFd {
    explicit OwnedFd(int descriptor = -1) : fd{descriptor} {}

    ~OwnedFd() {
        if (fd >= 0) {
            siginfo_t info{};
            static_cast<void>(waitid(P_PIDFD, static_cast<id_t>(fd), &info, WEXITED | WNOHANG));
            close(fd);
        }
    }

    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&&) = delete;
    OwnedFd& operator=(OwnedFd&&) = delete;

    int release() noexcept { return std::exchange(fd, -1); }

    int fd{-1};
};

struct Spawned {
    std::error_code error;
    std::shared_ptr<OwnedFd> pidfd;
    Launcher::Clock::time_point started;
};

Spawned run_spawn(std::vector<std::string>& args, std::vector<std::string>& environment,
                  const std::filesystem::path& directory,
                  const core::CancelToken* cancel = nullptr) {
    if (cancel != nullptr && cancel->cancelled()) {
        return {};
    }
    const std::vector<char*> c_args = c_array(args);
    const std::vector<char*> c_env = c_array(environment);
    const std::array<core::ChildFd, 3> fds{
        {
            {.target = STDIN_FILENO},
            {.target = STDOUT_FILENO},
            {.target = STDERR_FILENO},
        },
    };
    auto holder = std::make_shared<OwnedFd>();
    core::Child child;
    if (cancel != nullptr && cancel->cancelled()) {
        return {};
    }
    const std::error_code error = core::spawn(
        {
            .program = c_args.front(),
            .argv = c_args.data(),
            .envp = c_env.data(),
            .fds = fds,
            .directory = directory.empty() ? nullptr : directory.c_str(),
            .search_path = true,
            .new_session = true,
            .pidfd = true,
        },
        child);
    if (error) {
        return {.error = error, .pidfd = {}, .started = {}};
    }
    holder->fd = child.pidfd;
    return {.error = {}, .pidfd = std::move(holder), .started = Launcher::Clock::now()};
}

}  // namespace

std::size_t argv_budget() noexcept {
    const long arg_max = ::sysconf(_SC_ARG_MAX);
    if (std::cmp_less(arg_max, kFallbackArgvBudget)) {
        return kFallbackArgvBudget / 2;
    }
    return static_cast<std::size_t>(arg_max) / 2;
}

std::size_t open_argv_budget() noexcept {
    // Match fs/exec.c bprm_stack_limits(); musl's sysconf(_SC_ARG_MAX) is always 128 KiB.
    constexpr rlim_t most = rlim_t{6} << 20U;
    constexpr std::size_t headroom = std::size_t{16} << 10U;  // file name, #! line
    rlimit stack{};
    if (::getrlimit(RLIMIT_STACK, &stack) != 0) {
        return kFallbackArgvBudget - headroom;
    }
    const rlim_t limit = stack.rlim_cur == RLIM_INFINITY
                             ? most
                             : std::clamp<rlim_t>(stack.rlim_cur / 4,
                                                  static_cast<rlim_t>(kFallbackArgvBudget), most);
    return static_cast<std::size_t>(limit) - headroom;
}

std::size_t argv_bytes(const std::vector<std::string>& argv,
                       const std::vector<std::string>& env) noexcept {
    return add_saturated(measure_list(argv).bytes, measure_list(env).bytes);
}

bool argv_fits(const std::vector<std::string>& argv, const std::vector<std::string>& env,
               std::size_t budget) noexcept {
    const ArgvUsage args_usage = measure_list(argv);
    const ArgvUsage env_usage = measure_list(env);
    if (args_usage.oversized || env_usage.oversized) {
        return false;
    }
    return add_saturated(args_usage.bytes, env_usage.bytes) <= budget;
}

ArgvUsage measure_spawn(const std::vector<std::string>& argv,
                        const std::vector<std::string>& extra_env) noexcept {
    ArgvUsage usage = measure_list(argv);
    usage.bytes = add_saturated(usage.bytes, sizeof(char*));  // envp terminating nullptr
    const auto name_of = [](std::string_view variable) noexcept {
        return variable.substr(0, variable.find('='));
    };
    for (char** variable = environ; variable != nullptr && *variable != nullptr; ++variable) {
        const std::string_view own{*variable};
        const bool replaced =
            !extra_env.empty() &&
            std::ranges::any_of(extra_env,
                                [&, own_name = name_of(own)](const std::string& added) noexcept {
                                    return name_of(added) == own_name;
                                });
        if (!replaced) {
            account_entry(usage, own);
        }
    }
    for (const std::string& added : extra_env) {
        account_entry(usage, added);
    }
    return usage;
}

Launcher::Launcher(core::EventLoop& loop) : loop_{loop} {}

Launcher::~Launcher() {
    *alive_ = false;
    for (auto& [id, pending] : starting_) {
        pending.cancel.cancel();
        pending.lane.cancel();
    }
    starting_.clear();
    // The children go on; Nordend only stops listening. Non-blocking WNOHANG reaps children that
    // have already exited; still-running children are not waited for (in a longer-lived process
    // they would remain zombies until the process exits).
    for (auto& [pidfd, child] : children_) {
        loop_.remove(child.source);
        siginfo_t info{};
        static_cast<void>(waitid(P_PIDFD, static_cast<id_t>(pidfd), &info, WEXITED | WNOHANG));
        close(pidfd);
    }
}

void Launcher::cancel_starting() {
    for (auto& [id, pending] : starting_) {
        pending.cancel.cancel();
    }
    starting_.clear();
}

std::error_code Launcher::spawn(const std::vector<std::string>& argv,
                                const std::filesystem::path& directory,
                                std::span<const std::string> env,
                                std::function<void(Exit)> on_exit) {
    if (argv.empty()) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    std::vector<std::string> args = argv;
    std::vector<std::string> environment = child_environment(env);
    Spawned result = run_spawn(args, environment, directory);
    if (result.error) {
        return result.error;
    }
    const int pidfd = result.pidfd->fd;
    log::debug("launcher: started {} (pidfd {})", argv.front(), pidfd);
    watch(pidfd, result.started, std::move(on_exit));
    result.pidfd->release();
    return {};
}

void Launcher::spawn(fs::ProbeLanes& lanes, std::vector<std::string> argv,
                     std::filesystem::path directory, std::span<const std::string> env,
                     std::function<void(std::error_code)> on_started,
                     std::function<void(Exit)> on_exit) {
    if (argv.empty()) {
        if (on_started) {
            on_started(std::make_error_code(std::errc::invalid_argument));
        }
        return;
    }
    std::string program = argv.front();
    std::vector<std::string> environment = child_environment(env);
    const std::uint64_t id = next_start_++;
    const bool has_slash = program.find('/') != std::string::npos;

    std::filesystem::path route = directory;
    std::filesystem::path program_path;
    if (route.empty()) {
        route = has_slash ? std::filesystem::path{program} : std::filesystem::path{"/"};
    } else if (has_slash) {
        const std::filesystem::path raw{program};
        program_path = raw.is_absolute() ? raw : (directory / raw);
    }

    core::CancelToken cancel;
    const core::CancelToken lane = lanes.submit(
        route, program_path,
        [cancel, args = std::move(argv), environment = std::move(environment),
         directory = std::move(directory)](const core::CancelToken& /*token*/) mutable {
            return run_spawn(args, environment, directory, &cancel);
        },
        [this, alive = alive_, id, cancel, program = std::move(program),
         on_started = std::move(on_started),
         on_exit = std::move(on_exit)](const Spawned& result) mutable {
            if (!*alive) {
                return;
            }
            const bool cancelled = starting_.erase(id) == 0 || cancel.cancelled();
            if (!result.pidfd) {
                if (!cancelled && result.error && on_started) {
                    on_started(result.error);
                }
                return;
            }
            const int pidfd = result.pidfd->fd;
            log::debug("launcher: started {} (pidfd {})", program, pidfd);
            watch(pidfd, result.started, std::move(on_exit));
            result.pidfd->release();
            if (!cancelled && on_started) {
                on_started({});
            }
        });
    starting_.emplace(id, Pending{.cancel = std::move(cancel), .lane = lane});
}

void Launcher::watch(int pidfd, Clock::time_point started, std::function<void(Exit)> on_exit) {
    const core::EventLoop::SourceId source =
        loop_.add_fd(pidfd, POLLIN, [this, pidfd](short /*revents*/) { reap(pidfd); });
    try {
        children_.emplace(pidfd, Child{.pidfd = pidfd,
                                       .source = source,
                                       .started = started,
                                       .on_exit = std::move(on_exit)});
    } catch (...) {
        loop_.remove(source);
        throw;
    }
}

void Launcher::reap(int pidfd) {
    const auto it = children_.find(pidfd);
    if (it == children_.end()) {
        return;
    }
    Child child = std::move(it->second);
    children_.erase(it);
    loop_.remove(child.source);

    siginfo_t info{};
    Exit exit{.lifetime = Clock::now() - child.started};
    if (waitid(P_PIDFD, static_cast<id_t>(pidfd), &info, WEXITED) == 0) {
        if (info.si_code == CLD_EXITED) {
            exit.status = info.si_status;
        } else {
            exit.signal = info.si_status;
        }
    }
    close(pidfd);
    log::debug("launcher: pidfd {} ended, status {} signal {}", pidfd, exit.status, exit.signal);
    if (child.on_exit) {
        child.on_exit(exit);
    }
}

}  // namespace nordend::platform
