#include <array>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include <doctest/doctest.h>

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX, not in a header

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

struct Probed {
    std::string out;  // what the probe printed
    int status{0};    // its wait status
};

// Runs the sandbox probe with one argument and collects what it printed and how it ended.
Probed probe(const char* what) {
    std::array<int, 2> ends{-1, -1};
    REQUIRE(::pipe2(ends.data(), O_CLOEXEC) == 0);
    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    std::string program = NORDEND_SANDBOX_PROBE;
    std::string arg = what;
    std::array<char*, 3> argv{program.data(), arg.data(), nullptr};
    pid_t pid = -1;
    const int spawned =
        ::posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    REQUIRE(spawned == 0);
    Probed result;
    std::array<char, 256> buffer{};
    ssize_t got = 0;
    while ((got = ::read(ends[0], buffer.data(), buffer.size())) > 0) {
        result.out.append(buffer.data(), static_cast<std::size_t>(got));
    }
    ::close(ends[0]);
    ::waitpid(pid, &result.status, 0);
    return result;
}

bool killed_by_seccomp(const Probed& probed) {
    return WIFSIGNALED(probed.status) && WTERMSIG(probed.status) == SIGSYS;
}

}  // namespace

TEST_CASE("sandbox: what a picture needs still works") {
    const Probed allowed = probe("allowed");
    CHECK(allowed.out == "ok\n");
    CHECK(WIFEXITED(allowed.status));
}

TEST_CASE("sandbox: no file can be opened, no path looked at") {
    CHECK(probe("open").out == "EACCES\n");
    CHECK(probe("stat").out == "EACCES\n");
}

TEST_CASE("sandbox: no network, no programs, no new processes") {
    for (const char* what : {"socket", "exec", "fork", "thread"}) {
        INFO(what);
        const Probed probed = probe(what);
        CHECK(killed_by_seccomp(probed));
        CHECK(probed.out.empty());
    }
}

TEST_CASE("sandbox: the helper starts a process for a file, that process none") {
    const Probed probed = probe("one-a-file");
    CHECK(probed.out == "EACCES\nnarrowed\nkilled\n");
    CHECK(WIFEXITED(probed.status));
}

TEST_CASE("sandbox: threaded per-file cage allows std::thread and blocks everything else") {
    const Probed thread = probe("threaded-thread");
    CHECK(thread.out == "ok\n");
    CHECK(WIFEXITED(thread.status));

    CHECK(probe("threaded-open").out == "EACCES\n");
    CHECK(probe("threaded-clone3").out == "ENOSYS\n");

    for (const char* what : {"threaded-fork", "threaded-clone-bad", "threaded-clone-high",
                             "threaded-exec", "threaded-socket"}) {
        INFO(what);
        const Probed probed = probe(what);
        CHECK(probed.out == "killed\n");
        CHECK(WIFEXITED(probed.status));
    }
}

TEST_CASE("sandbox: no executable memory once closed" * doctest::skip(kSanitized)) {
    // A writable page mapped and made read-only, malloc and a memfd still work ("allowed").
    CHECK(probe("allowed").out == "ok\n");
    const Probed mapped = probe("mmap-exec");
    CHECK(killed_by_seccomp(mapped));
    CHECK(mapped.out.empty());
    const Probed protect = probe("mprotect-exec");
    CHECK(killed_by_seccomp(protect));
    CHECK(protect.out == "ok\n");  // PROT_READ alone went through first
    // READ_IMPLIES_EXEC inherited from outside is dropped: a writable page does not run.
    const Probed implied = probe("implied-exec");
    CHECK(WIFSIGNALED(implied.status));
    CHECK(WTERMSIG(implied.status) == SIGSEGV);
    CHECK(implied.out.empty());
}

TEST_CASE("sandbox: at most 4 GiB of memory" * doctest::skip(kSanitized)) {
    CHECK(probe("memory").out == "refused\n");
}

TEST_CASE("sandbox: landlock alone keeps files and TCP out") {
    const Probed probed = probe("landlock");
    if (probed.out == "no landlock\n") {
        MESSAGE("landlock is not available on this kernel");
        return;
    }
    CHECK(probed.out == "EACCES\nEACCES\n");  // the file, then the connection
}

TEST_CASE("sandbox: helper is not dumpable") {
    std::array<int, 2> out_pipe{-1, -1};
    std::array<int, 2> in_pipe{-1, -1};
    REQUIRE(::pipe2(out_pipe.data(), O_CLOEXEC) == 0);
    if (::pipe2(in_pipe.data(), O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        FAIL("pipe2 failed");
    }
    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
    std::string program = NORDEND_SANDBOX_PROBE;
    std::string arg = "dumpable";
    std::array<char*, 3> argv{program.data(), arg.data(), nullptr};
    pid_t pid = -1;
    const int spawned =
        ::posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(out_pipe[1]);
    ::close(in_pipe[0]);
    if (spawned != 0) {
        ::close(out_pipe[0]);
        ::close(in_pipe[1]);
        FAIL("posix_spawn failed");
    }

    std::string out;
    std::array<char, 64> buffer{};
    while (!out.contains('\n')) {
        const ssize_t got = ::read(out_pipe[0], buffer.data(), buffer.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        out.append(buffer.data(), static_cast<std::size_t>(got));
    }

    if constexpr (kSanitized) {
        CHECK(out == "1\n");
    } else {
        CHECK(out == "0\n");
        // Root (CAP_SYS_PTRACE) can still read /proc/<pid>/mem.
        if (out == "0\n" && ::geteuid() != 0) {
            const std::string mem_path = "/proc/" + std::to_string(pid) + "/mem";
            const int mem_fd = ::open(mem_path.c_str(), O_RDONLY | O_CLOEXEC);
            const int open_errno = errno;
            CHECK(mem_fd < 0);
            if (mem_fd < 0) {
                CHECK(open_errno == EACCES);
            } else {
                ::close(mem_fd);
            }
        }
    }

    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
