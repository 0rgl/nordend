// Tries one thing inside the preview helper's cage and says what happened, for
// tests/sandbox_test.cpp. Its argument says what: allowed (what a picture needs), open, stat,
// socket, exec, fork, memory (5 GiB), mmap-exec and mprotect-exec (executable memory),
// implied-exec (READ_IMPLIES_EXEC set before the cage: a writable page run as code), dumpable
// (reports whether PR_SET_DUMPABLE=0 is in force and waits for stdin EOF), or landlock
// (landlock alone: a file and a TCP connection), one-a-file (a process started in the helper's
// own cage, which narrows it and tries to start another), thread (std::thread in the default
// cage), or threaded-* (actions inside the narrowed cage with Threads::same_process).
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <netinet/in.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

#include "sandbox.hpp"

namespace isolate = nordend::isolate;

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

// Printed with write: stdio's buffers would need nothing more, but stay simple.
// A failed write exits with 2: the test then sees no answer and fails.
void say(std::string_view text) {
    if (::write(STDOUT_FILENO, text.data(), text.size()) != static_cast<ssize_t>(text.size()) ||
        ::write(STDOUT_FILENO, "\n", 1) != 1) {
        std::_Exit(2);
    }
}

void say_errno(int result) {
    if (result >= 0) {
        say("ok");
    } else if (errno == EACCES) {
        say("EACCES");
    } else {
        say("other error");
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 2;
    }
    const std::string_view what{
        argv[1]};  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (what == "implied-exec") {
        ::personality(READ_IMPLIES_EXEC);
        if (!isolate::enter_sandbox(isolate::Unexpected::kill).seccomp) {
            say("no sandbox");
            return 1;
        }
        auto* page = static_cast<unsigned char*>(
            ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (page == MAP_FAILED) {
            say("no page");
            return 1;
        }
#if defined(__x86_64__)
        page[0] = 0xc3;  // ret
#elif defined(__aarch64__)
        const std::uint32_t ret = 0xd65f03c0;
        std::memcpy(page, &ret, sizeof(ret));
        __builtin___clear_cache(reinterpret_cast<char*>(page),  // NOLINT: code as bytes
                                reinterpret_cast<char*>(page) + 4);
#endif
        reinterpret_cast<void (*)()>(page)();  // NOLINT: SIGSEGV unless the page runs
        say("executed");
        return 0;
    }
    if (what == "landlock") {
        if constexpr (!kSanitized) {
            // This mode skips enter_sandbox(); stay non-dumpable so any crash skips core dumping.
            static_cast<void>(::prctl(PR_SET_DUMPABLE, 0UL, 0UL, 0UL, 0UL));
        }
        // A file sure to exist on any system (no /etc/hostname in Nix's build sandbox): the
        // probe itself, so landlock refuses it rather than the lookup failing first.
        std::error_code error;
        const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
        if (error) {
            say("no /proc/self/exe");
            return 1;
        }
        if (isolate::restrict_file_system_and_network() == 0) {
            say("no landlock");
            return 0;
        }
        say_errno(::open(self.c_str(), O_RDONLY | O_CLOEXEC));
        const int tcp = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(9);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        say_errno(::connect(tcp, reinterpret_cast<sockaddr*>(&address),  // NOLINT: sockets
                            sizeof(address)));
        return 0;
    }
    if (what == "one-a-file") {
        if (!isolate::enter_sandbox(isolate::Unexpected::kill, isolate::Processes::one_a_file)
                 .seccomp) {
            say("no sandbox");
            return 1;
        }
        say_errno(::open("/etc/hostname", O_RDONLY | O_CLOEXEC));
        const pid_t child = ::fork();
        if (child == 0) {
            say(isolate::narrow_sandbox(isolate::Unexpected::kill) ? "narrowed" : "not narrowed");
            say_errno(::fork());  // killed
            ::_exit(0);
        }
        int status = 0;
        ::waitpid(child, &status, 0);
        say(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS ? "killed" : "not killed");
        return 0;
    }
    if (what.starts_with("threaded-")) {
        const std::string_view sub = what.substr(std::string_view{"threaded-"}.size());
        if (!isolate::enter_sandbox(isolate::Unexpected::kill, isolate::Processes::one_a_file,
                                    isolate::Threads::same_process)
                 .seccomp) {
            say("no sandbox");
            return 1;
        }
        const pid_t child = ::fork();
        if (child < 0) {
            say("no fork");
            return 1;
        }
        if (child == 0) {
            if (!isolate::narrow_sandbox(isolate::Unexpected::kill,
                                         isolate::Threads::same_process)) {
                say("not narrowed");
                ::_exit(1);
            }
            if (sub == "thread") {
                std::atomic<int> value{0};
                std::thread worker{[&value] { value.store(42); }};
                worker.join();
                say(value.load() == 42 ? "ok" : "failed");
            } else if (sub == "open") {
                say_errno(::open("/etc/hostname", O_RDONLY | O_CLOEXEC));
            } else if (sub == "clone3") {
#ifdef __NR_clone3
                std::array<std::uint64_t, 8> args{};  // CLONE_ARGS_SIZE_VER0, flags = 0
                const long result = ::syscall(__NR_clone3, args.data(), sizeof(args));
                if (result == 0) {
                    ::_exit(1);
                }
                say(result < 0 && errno == ENOSYS ? "ENOSYS" : "other");
#else
                say("ENOSYS");
#endif
            } else if (sub == "fork") {
                say_errno(::fork());  // killed
            } else if (sub == "clone-bad") {
                const long result = ::syscall(__NR_clone, SIGCHLD, 0UL, 0UL, 0UL, 0UL);  // killed
                if (result == 0) {
                    ::_exit(1);
                }
                say("returned");
            } else if (sub == "clone-high") {
                // Valid glibc flags in low 32 bits, non-zero bit in high 32 bits: must be killed.
                const std::uint64_t flags = (std::uint64_t{1} << 32U) | 0x3d0f00ULL;
                const long result = ::syscall(__NR_clone, flags, 0UL, 0UL, 0UL, 0UL);  // killed
                if (result == 0) {
                    ::_exit(1);
                }
                say("returned");
            } else if (sub == "exec") {
                ::execl("/bin/true", "true", nullptr);  // killed
                say("returned");
            } else if (sub == "socket") {
                say_errno(::socket(AF_INET, SOCK_STREAM, 0));  // killed
            }
            ::_exit(0);
        }
        int child_status = 0;
        while (::waitpid(child, &child_status, 0) < 0 && errno == EINTR) {
        }
        if (WIFSIGNALED(child_status) && WTERMSIG(child_status) == SIGSYS) {
            say("killed");
        } else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
            say("failed");
        }
        return 0;
    }
    const isolate::SandboxStatus status = isolate::enter_sandbox(isolate::Unexpected::kill);
    if (!status.seccomp) {
        say("no sandbox");
        return 1;
    }
    if (what == "allowed") {
        const int fd = ::memfd_create("probe", MFD_CLOEXEC);
        // Memory that is not executable can still be mapped and protected.
        void* page =
            ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        const bool mapped = page != MAP_FAILED && ::mprotect(page, 4096, PROT_READ) == 0;
        void* memory = std::malloc(std::size_t{64} << 20);  // NOLINT: the allocator's calls
        std::memset(memory, 1, std::size_t{64} << 20);
        std::free(memory);  // NOLINT
        struct stat info{};
        bool fine = mapped && fd >= 0 && ::ftruncate(fd, 4096) == 0 && ::fstat(fd, &info) == 0 &&
                    info.st_size == 4096;
        // stdio, as a library's warning uses it: writev and readv with musl.
        fine = fine && std::fputs("probe: stdio\n", stderr) >= 0 && std::fflush(stderr) == 0;
        if (FILE* const file = ::fdopen(::fcntl(fd, F_DUPFD_CLOEXEC, 0), "r")) {
            std::array<char, 16> bytes{};
            fine = fine && std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
            std::fclose(file);  // NOLINT(cert-err33-c,cppcoreguidelines-owning-memory): read only
        } else {
            fine = false;
        }
        say(fine ? "ok" : "failed");
    } else if (what == "open") {
        say_errno(::open("/etc/hostname", O_RDONLY | O_CLOEXEC));
    } else if (what == "stat") {
        struct stat info{};
        say_errno(::stat("/etc", &info));
    } else if (what == "socket") {
        say_errno(::socket(AF_INET, SOCK_STREAM, 0));  // killed before it returns
    } else if (what == "exec") {
        ::execl("/bin/true", "true", nullptr);  // killed
        say("returned");
    } else if (what == "fork") {
        say_errno(::fork());  // killed
    } else if (what == "thread") {
        std::thread worker{[] {}};  // killed
        worker.join();
        say("ok");
    } else if (what == "mmap-exec") {
        void* code = ::mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                            0);  // killed
        say(code == MAP_FAILED ? "refused" : "granted");
    } else if (what == "mprotect-exec") {
        void* page =
            ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) {
            say("no page");
            return 1;
        }
        say_errno(::mprotect(page, 4096, PROT_READ));              // ok
        say_errno(::mprotect(page, 4096, PROT_READ | PROT_EXEC));  // killed
    } else if (what == "memory") {
        void* huge = ::mmap(nullptr, std::size_t{5} << 30, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        say(huge == MAP_FAILED ? "refused" : "granted");
    } else if (what == "dumpable") {
        say(status.non_dumpable ? "0" : "1");
        // Stay alive until the test closes stdin so it can also verify /proc/<pid>/mem access.
        char byte = 0;
        while (::read(STDIN_FILENO, &byte, 1) < 0 && errno == EINTR) {
        }
    }
    return 0;
}
