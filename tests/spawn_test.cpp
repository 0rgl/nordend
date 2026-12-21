#include "nordend/core/spawn.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

extern char** environ;  // NOLINT(readability-redundant-declaration): unistd.h hides it in C++

namespace {

using Spawn =
    std::function<std::error_code(const nordend::core::SpawnOptions&, nordend::core::Child&)>;

struct Run {
    std::error_code error;
    int status{-1};
    std::string out;
};

// sh -c script, its stdout read through a pipe on target out_fd, waited for.
Run run(const Spawn& spawn, const std::string& script, nordend::core::SpawnOptions options = {},
        int out_fd = STDOUT_FILENO) {
    std::array<int, 2> ends{-1, -1};
    REQUIRE(pipe2(ends.data(), O_CLOEXEC) == 0);
    const auto [read_end, write_end] = ends;
    std::string sh = "/bin/sh";
    std::string dash_c = "-c";
    std::string text = script;
    std::array<char*, 4> argv{sh.data(), dash_c.data(), text.data(), nullptr};
    const std::array<nordend::core::ChildFd, 2> fds{
        {
            {.target = STDIN_FILENO},
            {.target = out_fd, .source = write_end},
        },
    };
    if (options.program == nullptr) {
        options.program = sh.c_str();
    }
    options.argv = argv.data();
    if (options.envp == nullptr) {
        options.envp = environ;
    }
    options.fds = fds;
    nordend::core::Child child;
    Run result;
    result.error = spawn(options, child);
    close(write_end);
    std::array<char, 256> buffer{};
    ssize_t got = 0;
    while ((got = read(read_end, buffer.data(), buffer.size())) > 0) {
        result.out.append(buffer.data(), static_cast<std::size_t>(got));
    }
    close(read_end);
    if (result.error) {
        return result;
    }
    if (options.pidfd) {
        CHECK(child.pid == -1);
        siginfo_t info{};
        REQUIRE(waitid(P_PIDFD, static_cast<id_t>(child.pidfd), &info, WEXITED) == 0);
        close(child.pidfd);
        result.status = info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
    } else {
        int status = 0;
        REQUIRE(waitpid(child.pid, &status, 0) == child.pid);
        result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    return result;
}

void check_spawn(const Spawn& spawn) {
    SUBCASE("the exit status and the output") {
        const Run done = run(spawn, "echo out; exit 3");
        CHECK(done.error.value() == 0);
        CHECK(done.status == 3);
        CHECK(done.out == "out\n");
    }
    SUBCASE("a pidfd instead of a pid") {
        const Run done = run(spawn, "exit 4", {.pidfd = true});
        CHECK(done.status == 4);
    }
    SUBCASE("a descriptor that is not given is closed, close-on-exec or not") {
        const int leaked = fcntl(STDERR_FILENO, F_DUPFD, 10);  // no FD_CLOEXEC
        REQUIRE(leaked >= 10);
        const Run done = run(spawn, "test -e /proc/self/fd/" + std::to_string(leaked) +
                                        " && echo open || echo closed");
        close(leaked);
        CHECK(done.out == "closed\n");
    }
    SUBCASE("a target above stderr") {
        const Run done = run(spawn, "echo five >&5", {}, 5);
        CHECK(done.status == 0);
        CHECK(done.out == "five\n");
    }
    SUBCASE("the directory and the environment") {
        std::string variable = "NORDEND_SPAWN=here";
        std::array<char*, 2> env{variable.data(), nullptr};
        const Run done =
            run(spawn, "echo \"$PWD $NORDEND_SPAWN\"", {.envp = env.data(), .directory = "/"});
        CHECK(done.out == "/ here\n");
    }
    SUBCASE("a new session") {
        // The sixth field of /proc/PID/stat is the session.
        const Run done = run(spawn, "test \"$(cut -d' ' -f6 /proc/$$/stat)\" -eq $$ && echo leader",
                             {.new_session = true});
        CHECK(done.out == "leader\n");
    }
    SUBCASE("PATH is searched for a name") {
        const Run done = run(spawn, "exit 0", {.program = "sh", .search_path = true});
        CHECK(done.error.value() == 0);
        CHECK(done.status == 0);
    }
    SUBCASE("a program that is not there") {
        const Run done =
            run(spawn, "exit 0", {.program = "nordend-no-such-program", .search_path = true});
        CHECK(done.error.value() == ENOENT);
        const Run path = run(spawn, "exit 0", {.program = "/nonexistent/nordend"});
        CHECK(path.error.value() == ENOENT);
        const Run empty = run(spawn, "exit 0", {.program = "", .search_path = true});
        CHECK(empty.error.value() == ENOENT);
    }
    SUBCASE("default signals, none blocked") {
        // Ignored and blocked here: the child still dies of it.
        struct sigaction ignore{};
        ignore.sa_handler = SIG_IGN;  // NOLINT(cppcoreguidelines-pro-type-union-access)
        struct sigaction before{};
        sigaction(SIGUSR1, &ignore, &before);
        sigset_t usr1{};
        sigemptyset(&usr1);
        sigaddset(&usr1, SIGUSR1);
        sigset_t mask{};
        pthread_sigmask(SIG_BLOCK, &usr1, &mask);
        const Run done = run(spawn, "kill -USR1 $$; sleep 5; exit 0");
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        sigaction(SIGUSR1, &before, nullptr);
        CHECK(done.status == 128 + SIGUSR1);
    }
}

struct ScopedEnv {
    std::string name;
    bool had_value{false};
    std::string old_value;

    ScopedEnv(std::string variable, const char* value) : name{std::move(variable)} {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
        if (const char* const old = std::getenv(name.c_str()); old != nullptr) {
            had_value = true;
            old_value = old;
        }
        if (value != nullptr) {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
            ::setenv(name.c_str(), value, 1);
        } else {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
            ::unsetenv(name.c_str());
        }
    }

    ~ScopedEnv() {
        nordend::core::clear_process_only_env();
        if (had_value) {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
            ::setenv(name.c_str(), old_value.c_str(), 1);
        } else {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
            ::unsetenv(name.c_str());
        }
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    ScopedEnv& operator=(ScopedEnv&&) = delete;
};

void check_process_only_env(const Spawn& spawn) {
    static constexpr const char* kVar = "LIBGL_ALWAYS_SOFTWARE";
    static constexpr const char* kScript =
        R"(if [ "${LIBGL_ALWAYS_SOFTWARE+x}" = x ]; then printf 'set:%s\n' "$LIBGL_ALWAYS_SOFTWARE"; else printf 'unset\n'; fi)";

    SUBCASE("omitted from children when set by Nordend") {
        const ScopedEnv env{kVar, nullptr};
        CHECK(nordend::core::set_process_only_env(kVar, "1"));
        // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
        const char* const in_parent = std::getenv(kVar);
        REQUIRE(in_parent != nullptr);
        CHECK(std::string_view{in_parent} == "1");

        const Run done = run(spawn, kScript);
        CHECK(done.error.value() == 0);
        CHECK(done.status == 0);
        CHECK(done.out == "unset\n");
    }

    SUBCASE("preserved for children when already set before startup") {
        const ScopedEnv env{kVar, "1"};
        CHECK_FALSE(nordend::core::set_process_only_env(kVar, "1"));

        const Run done = run(spawn, kScript);
        CHECK(done.error.value() == 0);
        CHECK(done.status == 0);
        CHECK(done.out == "set:1\n");
    }

    SUBCASE("restored to user's original value for children when overridden for Nordend") {
        const ScopedEnv env{kVar, "0"};
        CHECK_FALSE(nordend::core::set_process_only_env(kVar, "1"));
        // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
        const char* const in_parent = std::getenv(kVar);
        REQUIRE(in_parent != nullptr);
        CHECK(std::string_view{in_parent} == "1");

        const Run done = run(spawn, kScript);
        CHECK(done.error.value() == 0);
        CHECK(done.status == 0);
        CHECK(done.out == "set:0\n");
    }

    SUBCASE("invalid names are ignored without affecting children") {
        const ScopedEnv env{kVar, "1"};
        CHECK_FALSE(nordend::core::set_process_only_env("", "1"));
        CHECK_FALSE(nordend::core::set_process_only_env("BAD=NAME", "1"));

        const Run done = run(spawn, kScript);
        CHECK(done.error.value() == 0);
        CHECK(done.status == 0);
        CHECK(done.out == "set:1\n");
    }
}

}  // namespace

TEST_CASE("spawn: the program gets what it is given and nothing more") {
    check_spawn([](const nordend::core::SpawnOptions& options, nordend::core::Child& child) {
        return nordend::core::spawn(options, child);
    });
    check_process_only_env(
        [](const nordend::core::SpawnOptions& options, nordend::core::Child& child) {
            return nordend::core::spawn(options, child);
        });
}

TEST_CASE("spawn: the same with clone (musl's way)") {
    check_spawn([](const nordend::core::SpawnOptions& options, nordend::core::Child& child) {
        return nordend::core::spawn_clone(options, child);
    });
    check_process_only_env(
        [](const nordend::core::SpawnOptions& options, nordend::core::Child& child) {
            return nordend::core::spawn_clone(options, child);
        });
}
