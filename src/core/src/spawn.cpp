#include "nordend/core/spawn.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <sched.h>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__SANITIZE_THREAD__)
#  define NORDEND_TSAN
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define NORDEND_TSAN
#  endif
#endif

#ifndef CLONE_PIDFD
#  define CLONE_PIDFD 0x00001000  // linux/sched.h, Linux 5.2
#endif

namespace nordend::core {
namespace {

constexpr int kFirstClosed = 3;  // after stdin, stdout and stderr

struct ChildEnvOverride {
    std::string name;
    bool had_value{false};
    std::string original;  // "NAME=value" when had_value is true
};

struct ProcessOnlyEnvState {
    std::atomic<bool> active{false};
    std::mutex mutex;
    std::vector<ChildEnvOverride> overrides;
};

ProcessOnlyEnvState& process_only_env() {
    static ProcessOnlyEnvState state;
    return state;
}

// Filters options.envp for a child process when Nordend set process-only variables: zero
// allocation when no overrides are active.
class FilteredEnv {
public:
    explicit FilteredEnv(char* const* input) : envp_{input} {
        ProcessOnlyEnvState& state = process_only_env();
        if (input == nullptr || !state.active.load(std::memory_order_acquire)) {
            return;
        }
        {
            const std::scoped_lock lock{state.mutex};
            if (state.overrides.empty()) {
                return;
            }
            overrides_ = state.overrides;
        }
        std::size_t count = 0;
        while (input[count] != nullptr) {
            ++count;
        }
        pointers_.reserve(count + 1);
        for (std::size_t i = 0; i < count; ++i) {
            char* const entry = input[i];
            const std::string_view text{entry};
            const std::string_view key = text.substr(0, text.find('='));
            const auto found = std::ranges::find(overrides_, key, &ChildEnvOverride::name);
            if (found == overrides_.end()) {
                pointers_.push_back(entry);
            } else if (found->had_value) {
                pointers_.push_back(found->original.data());
            }
        }
        pointers_.push_back(nullptr);
        envp_ = pointers_.data();
    }

    [[nodiscard]] char* const* envp() const noexcept { return envp_; }

private:
    std::vector<ChildEnvOverride> overrides_;
    std::vector<char*> pointers_;
    char* const* envp_{nullptr};
};

// The targets from kFirstClosed on, sorted: the descriptors the child keeps above stderr.
std::vector<int> kept_above_stderr(std::span<const ChildFd> fds) {
    std::vector<int> kept;
    for (const ChildFd& fd : fds) {
        if (fd.target >= kFirstClosed) {
            kept.push_back(fd.target);
        }
    }
    std::ranges::sort(kept);
    const auto [first, last] = std::ranges::unique(kept);
    kept.erase(first, last);
    return kept;
}

int null_flags(int target) { return target == STDIN_FILENO ? O_RDONLY : O_WRONLY; }

#ifdef __GLIBC__

// posix_spawn's attributes and file actions, released on every path.
struct SpawnSetup {
    SpawnSetup() {
        posix_spawnattr_init(&attr);
        posix_spawn_file_actions_init(&actions);
    }

    ~SpawnSetup() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
    }

    SpawnSetup(const SpawnSetup&) = delete;
    SpawnSetup& operator=(const SpawnSetup&) = delete;
    SpawnSetup(SpawnSetup&&) = delete;
    SpawnSetup& operator=(SpawnSetup&&) = delete;

    posix_spawnattr_t attr{};
    posix_spawn_file_actions_t actions{};
};

// The first error of the attributes and file actions: without one of them the child would
// start with less taken away than asked.
int prepare(const SpawnOptions& options, SpawnSetup& setup) {
    int error = 0;
    const auto check = [&error](int result) {
        if (error == 0) {
            error = result;
        }
    };
    sigset_t none{};
    sigemptyset(&none);
    sigset_t all{};
    sigfillset(&all);
    check(posix_spawnattr_setsigmask(&setup.attr, &none));
    check(posix_spawnattr_setsigdefault(&setup.attr, &all));
    check(posix_spawnattr_setflags(
        &setup.attr, options.new_session
                         ? POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID
                         : POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));
    for (const ChildFd& fd : options.fds) {
        check(fd.source < 0
                  ? posix_spawn_file_actions_addopen(&setup.actions, fd.target, "/dev/null",
                                                     null_flags(fd.target), 0)
                  : posix_spawn_file_actions_adddup2(&setup.actions, fd.source, fd.target));
    }
    int next = kFirstClosed;
    for (const int kept : kept_above_stderr(options.fds)) {
        for (; next < kept; ++next) {
            check(posix_spawn_file_actions_addclose(&setup.actions, next));
        }
        next = kept + 1;
    }
    check(posix_spawn_file_actions_addclosefrom_np(&setup.actions, next));
    if (options.directory != nullptr) {
        check(posix_spawn_file_actions_addchdir_np(&setup.actions, options.directory));
    }
    return error;
}

std::error_code spawn_posix(const SpawnOptions& options, Child& child) {
    child = {};
    SpawnSetup setup;
    int error = prepare(options, setup);
    if (error != 0) {
        return {error, std::generic_category()};
    }
    const FilteredEnv filtered{options.envp};
    char* const* const envp = filtered.envp();
    if (options.pidfd) {
        error = options.search_path ? pidfd_spawnp(&child.pidfd, options.program, &setup.actions,
                                                   &setup.attr, options.argv, envp)
                                    : pidfd_spawn(&child.pidfd, options.program, &setup.actions,
                                                  &setup.attr, options.argv, envp);
    } else {
        error = options.search_path ? posix_spawnp(&child.pid, options.program, &setup.actions,
                                                   &setup.attr, options.argv, envp)
                                    : posix_spawn(&child.pid, options.program, &setup.actions,
                                                  &setup.attr, options.argv, envp);
    }
    return {error, std::generic_category()};
}

#endif

// Where execve looks: the program itself, or each directory of PATH in turn, as execvp does.
std::vector<std::string> exec_paths(const SpawnOptions& options) {
    const std::string_view program{options.program};
    if (!options.search_path || program.find('/') != std::string_view::npos) {
        return {std::string{program}};
    }
    const char* variable = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe): read only
    std::string_view path = variable != nullptr ? variable : "/usr/local/bin:/bin:/usr/bin";
    std::vector<std::string> paths;
    while (true) {
        const std::size_t colon = path.find(':');
        const std::string_view directory = path.substr(0, colon);
        paths.push_back(std::string{directory.empty() ? "." : directory} + "/" +
                        std::string{program});
        if (colon == std::string_view::npos) {
            break;
        }
        path.remove_prefix(colon + 1);
    }
    return paths;
}

// What the child needs, made before clone: it allocates nothing and calls no library code but
// syscall(). It shares Nordend's memory (CLONE_VM) while Nordend's thread waits (CLONE_VFORK).
struct ChildPlan {
    const SpawnOptions* options;
    const int* kept;  // sorted
    std::size_t kept_count;
    const char* const* paths;
    std::size_t path_count;
    int report;         // close-on-exec pipe: the errno the child failed on, nothing after execve
    unsigned fd_limit;  // RLIMIT_NOFILE: no descriptor at or above it
};

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): an attribute
#define NORDEND_CHILD_CODE __attribute__((no_sanitize("address", "thread", "undefined")))

[[noreturn]] NORDEND_CHILD_CODE void fail(int report, int error) {
    syscall(SYS_write, report, &error, sizeof error);
    syscall(SYS_exit_group, 127);
    __builtin_unreachable();
}

// Closes [from, to): close_range, or one by one up to the limit where it is missing (Linux
// before 5.9, a seccomp profile that does not know it), as glibc's closefrom does.
NORDEND_CHILD_CODE void close_between(int report, unsigned from, unsigned to, unsigned limit) {
    if (from >= to || syscall(SYS_close_range, from, to - 1, 0U) == 0) {
        return;
    }
    if (errno != ENOSYS && errno != EPERM) {
        fail(report, errno);
    }
    for (unsigned fd = from; fd < to && fd < limit; ++fd) {
        syscall(SYS_close, fd);
    }
}

// An execve error of one PATH entry, not of the program: the next entry is tried, as glibc does.
NORDEND_CHILD_CODE bool try_next(int error) {
    return error == ENOENT || error == ENOTDIR || error == EACCES || error == ESTALE ||
           error == ENODEV || error == ETIMEDOUT || error == ENAMETOOLONG;
}

NORDEND_CHILD_CODE int run_child(void* data) {
    const ChildPlan& plan = *static_cast<const ChildPlan*>(data);
    const SpawnOptions& options = *plan.options;
    // The kernel's sigaction: all zero is SIG_DFL with no flags, on every architecture. The
    // child has its own handlers (no CLONE_SIGHAND).
    std::array<unsigned long, 8> kernel_action{};  // NOLINT(google-runtime-int): the kernel's
    for (int signal = 1; signal < NSIG; ++signal) {
        if (signal != SIGKILL && signal != SIGSTOP) {
            syscall(SYS_rt_sigaction, signal, kernel_action.data(), nullptr, NSIG / 8);
        }
    }
    int report = plan.report;
    int above = kFirstClosed;
    if (plan.kept_count > 0 && plan.kept[plan.kept_count - 1] >= above) {
        above = plan.kept[plan.kept_count - 1] + 1;
    }
    if (report < above) {  // out of the targets' way
        report = static_cast<int>(syscall(SYS_fcntl, report, F_DUPFD_CLOEXEC, above));
        if (report < 0) {
            fail(plan.report, errno);
        }
    }
    if (options.new_session && syscall(SYS_setsid) < 0) {
        fail(report, errno);
    }
    for (const ChildFd& fd : options.fds) {
        int source = fd.source;
        if (source < 0) {
            const int flags = null_flags(fd.target) | O_CLOEXEC;  // NOLINT(bugprone-signed-bitwise)
            source = static_cast<int>(syscall(SYS_openat, AT_FDCWD, "/dev/null", flags));
            if (source < 0) {
                fail(report, errno);
            }
        }
        const long done = source == fd.target ? syscall(SYS_fcntl, source, F_SETFD, 0)
                                              : syscall(SYS_dup3, source, fd.target, 0);
        if (done < 0) {
            fail(report, errno);
        }
        if (fd.source < 0 && source != fd.target) {
            syscall(SYS_close, source);
        }
    }
    auto next = static_cast<unsigned>(kFirstClosed);
    for (std::size_t i = 0; i < plan.kept_count; ++i) {
        const auto kept = static_cast<unsigned>(plan.kept[i]);
        close_between(report, next, kept, plan.fd_limit);
        next = kept + 1;
    }
    close_between(report, next, static_cast<unsigned>(report), plan.fd_limit);
    close_between(report, static_cast<unsigned>(report) + 1, ~0U, plan.fd_limit);
    if (options.directory != nullptr && syscall(SYS_chdir, options.directory) < 0) {
        fail(report, errno);
    }
    const std::array<unsigned long, 2> no_signals{};  // NOLINT(google-runtime-int): the kernel's
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, no_signals.data(), nullptr, NSIG / 8);
    int error = ENOENT;
    bool denied = false;
    for (std::size_t i = 0; i < plan.path_count; ++i) {
        syscall(SYS_execve, plan.paths[i], options.argv, options.envp);
        error = errno;
        denied = denied || error == EACCES;
        if (!try_next(error)) {
            break;
        }
    }
    fail(report, denied && try_next(error) ? EACCES : error);
}

// RLIMIT_NOFILE's current limit, for closing one by one; at most 2^20.
unsigned fd_limit() {
    constexpr unsigned most = 1U << 20U;
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur > most) {
        return most;
    }
    return static_cast<unsigned>(limit.rlim_cur);
}

// The child's stack: run_child's frame and the system calls', with room to spare.
constexpr std::size_t kChildStack = std::size_t{64} << 10U;

}  // namespace

std::error_code spawn(const SpawnOptions& options, Child& child) {
#ifdef __GLIBC__
    return spawn_posix(options, child);
#else
    return spawn_clone(options, child);
#endif
}

std::error_code spawn_clone(const SpawnOptions& options, Child& child) {
    child = {};
    if (options.program == nullptr || *options.program == '\0') {
        return std::make_error_code(std::errc::no_such_file_or_directory);
    }
    const FilteredEnv filtered{options.envp};
    SpawnOptions effective = options;
    effective.envp = filtered.envp();
    const std::vector<int> kept = kept_above_stderr(effective.fds);
    const std::vector<std::string> paths = exec_paths(effective);
    std::vector<const char*> path_pointers;
    path_pointers.reserve(paths.size());
    for (const std::string& path : paths) {
        path_pointers.push_back(path.c_str());
    }
    void* const stack = mmap(nullptr, kChildStack, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        return {errno, std::generic_category()};
    }
    std::array<int, 2> report{-1, -1};
    if (pipe2(report.data(), O_CLOEXEC) != 0) {
        const int error = errno;
        munmap(stack, kChildStack);
        return {error, std::generic_category()};
    }
    const auto [read_end, write_end] = report;
    const ChildPlan plan{
        .options = &effective,
        .kept = kept.data(),
        .kept_count = kept.size(),
        .paths = path_pointers.data(),
        .path_count = path_pointers.size(),
        .report = write_end,
        .fd_limit = fd_limit(),
    };

    // No handler of Nordend's or of the libc may run in the child before it has the defaults:
    // every signal blocked, the libc's own too, which pthread_sigmask leaves alone.
    // NOLINTNEXTLINE(google-runtime-int): the kernel's sigset
    const std::array<unsigned long, 2> all{~0UL, ~0UL};
    std::array<unsigned long, 2> before{};  // NOLINT(google-runtime-int): the kernel's sigset
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, all.data(), before.data(), NSIG / 8);
    int pidfd = -1;
#ifdef NORDEND_TSAN
    const int flags = CLONE_VFORK | SIGCHLD | (options.pidfd ? CLONE_PIDFD : 0);
    // ThreadSanitizer's clone cannot take CLONE_VM: the child gets a copy of the memory instead,
    // and returns from the system call on it. parent_tid, where the pidfd goes, is the third
    // argument on every architecture.
    const auto pid =
        static_cast<pid_t>(syscall(SYS_clone, flags, nullptr, &pidfd, nullptr, nullptr));
    if (pid == 0) {
        run_child(const_cast<ChildPlan*>(&plan));  // NOLINT(cppcoreguidelines-pro-type-const-cast)
    }
#else
    const int flags = CLONE_VM | CLONE_VFORK | SIGCHLD | (options.pidfd ? CLONE_PIDFD : 0);
    // The stack grows down: clone takes its top.
    const pid_t pid = ::clone(run_child, static_cast<char*>(stack) + kChildStack,
                              flags,  // NOLINTNEXTLINE: clone's void*
                              const_cast<ChildPlan*>(&plan), &pidfd);
#endif
    const int clone_error = errno;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, before.data(), nullptr, NSIG / 8);
    munmap(stack, kChildStack);
    close(write_end);
    if (pid < 0) {
        close(read_end);
        return {clone_error, std::generic_category()};
    }

    // The child has run execve or ended: an errno here, or nothing (end of file).
    int error = 0;
    ssize_t got = read(read_end, &error, sizeof error);
    while (got < 0 && errno == EINTR) {
        got = read(read_end, &error, sizeof error);
    }
    if (got < 0) {  // not known whether it started: stopped
        error = errno;
        kill(pid, SIGKILL);
    }
    close(read_end);
    if (got < 0 || got == sizeof error) {
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        if (pidfd >= 0) {
            close(pidfd);
        }
        return {error, std::generic_category()};
    }
    child = options.pidfd ? Child{.pidfd = pidfd} : Child{.pid = pid};
    return {};
}

bool set_process_only_env(std::string_view name, std::string_view value) {
    if (name.empty() || name.contains('=')) {
        return false;
    }
    const std::string key{name};
    const std::string val{value};
    ProcessOnlyEnvState& state = process_only_env();
    const std::scoped_lock lock{state.mutex};
    const auto found = std::ranges::find(state.overrides, key, &ChildEnvOverride::name);
    if (found != state.overrides.end()) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): called while single-threaded at startup
        if (::setenv(key.c_str(), val.c_str(), 1) != 0) {
            return false;
        }
        return !found->had_value;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe): called while single-threaded at startup
    const char* const existing = std::getenv(key.c_str());
    const bool was_absent = (existing == nullptr);
    if (!was_absent && std::string_view{existing} == val) {
        return false;
    }
    // Capture before ::setenv(), which may reallocate environ and invalidate existing.
    std::string original = was_absent ? std::string{} : (key + "=" + existing);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): called while single-threaded at startup
    if (::setenv(key.c_str(), val.c_str(), 1) != 0) {
        return false;
    }
    state.overrides.push_back(
        {.name = key, .had_value = !was_absent, .original = std::move(original)});
    state.active.store(true, std::memory_order_release);
    return was_absent;
}

void clear_process_only_env() {
    ProcessOnlyEnvState& state = process_only_env();
    const std::scoped_lock lock{state.mutex};
    state.overrides.clear();
    state.active.store(false, std::memory_order_release);
}

}  // namespace nordend::core
