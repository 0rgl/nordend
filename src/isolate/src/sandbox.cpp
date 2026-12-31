#include "sandbox.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <system_error>
#include <thread>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace nordend::isolate {
namespace {

#if defined(__x86_64__)
constexpr std::uint32_t kArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr std::uint32_t kArch = AUDIT_ARCH_AARCH64;
#else
#  error "the preview helper's seccomp filter knows x86_64 and aarch64 only"
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

}  // namespace

#if defined(__SANITIZE_ADDRESS__)
// LeakSanitizer checks at exit with a tracer (clone and ptrace): the cage forbids both, so the
// processes that live in it (the helper, the test probe) leave the leak check to Nordend's own.
extern "C" int __lsan_is_turned_off() { return 1; }  // NOLINT(readability-identifier-naming)
#endif

namespace {

// 4 GiB of address space: a 200 MP picture (the decoders' limit) is 800 MB of pixels, plus the
// file and the decoders' buffers.
// Landlock's ruleset and its newer rights as the kernel's ABI fixes them, so that Nordend builds
// against older kernel headers too (Ubuntu 24.04 has 6.8's, before ABI 5 and 6); which of them a
// kernel takes is asked at run time (its ABI version).
struct RulesetAttr {
    std::uint64_t handled_access_fs{0};
    std::uint64_t handled_access_net{0};  // ABI 4
    std::uint64_t scoped{0};              // ABI 6
};

constexpr std::uint64_t kAccessFsIoctlDev = std::uint64_t{1} << 15U;        // ABI 5
constexpr std::uint64_t kScopeAbstractUnixSocket = std::uint64_t{1} << 0U;  // ABI 6
constexpr std::uint64_t kScopeSignal = std::uint64_t{1} << 1U;              // ABI 6
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
static_assert(kAccessFsIoctlDev == LANDLOCK_ACCESS_FS_IOCTL_DEV);
#endif
#ifdef LANDLOCK_SCOPE_SIGNAL
static_assert(kScopeAbstractUnixSocket == LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET);
static_assert(kScopeSignal == LANDLOCK_SCOPE_SIGNAL);
// The same place for each field; newer headers' struct goes on past scoped (48 bytes in Fedora
// 43's, Arch's), and a kernel takes a shorter one: only the fields Nordend fills must line up.
static_assert(offsetof(RulesetAttr, handled_access_net) ==
              offsetof(landlock_ruleset_attr, handled_access_net));
static_assert(offsetof(RulesetAttr, scoped) == offsetof(landlock_ruleset_attr, scoped));
#endif

constexpr rlim_t kAddressSpace = rlim_t{4} << 30;
constexpr rlim_t kFiles = 32;

// The system calls a picture needs (measured with strace on JPEG, PNG, WebP, JPEG XL, ORF and
// DNG), and the helper's own: its socket, its memfd, malloc_trim.
constexpr std::array kAllowed{
    // reading the file Nordend sent, and talking to Nordend
    __NR_read,
    __NR_pread64,
    __NR_write,
    __NR_readv,  // musl's stdio reads and writes through these
    __NR_writev,
    __NR_recvmsg,
    __NR_sendmsg,
    __NR_ppoll,
#ifdef __NR_poll
    __NR_poll,
#endif
    __NR_lseek,
    __NR_close,
    __NR_fcntl,
    __NR_fstat,
    // memory and the pixels' memfd (mmap and mprotect: below, never executable)
    __NR_munmap,
    __NR_mremap,
    __NR_brk,
    __NR_madvise,
    __NR_memfd_create,
    __NR_ftruncate,
    // what the C and C++ libraries use underneath
    __NR_futex,
    __NR_getrandom,
    __NR_clock_gettime,
    __NR_rt_sigreturn,
    __NR_rt_sigprocmask,
    __NR_exit,
    __NR_exit_group,
};

// Sanitizer builds (tests only): their runtimes need a few more (ASan checks whether memory is
// readable through a pipe: pipe2 and ioctl, seen in a snapshot with NORDEND_SANDBOX_REPORT=1).
constexpr std::array kAllowedSanitized{
    __NR_sigaltstack,       __NR_gettid,    __NR_getpid,
    __NR_sched_yield,       __NR_prctl,     __NR_rt_sigaction,
    __NR_sched_getaffinity, __NR_tgkill,    __NR_nanosleep,
    __NR_clock_nanosleep,   __NR_getrlimit, __NR_prlimit64,
    __NR_readlinkat,        __NR_pipe2,     __NR_ioctl,
#ifdef __NR_readlink
    __NR_readlink,
#endif
};

// Memory that may be mapped or changed, but never made executable once the cage is closed: the
// libraries are loaded before, and no decoder makes code at run time. Without it, a decoder bug
// could not write code and then run it; only code already there could be reused (issue #70).
constexpr std::array kNeverExecutable{__NR_mmap, __NR_mprotect};

// Opening a path fails with EACCES: a library that tries gets an error, not a dead helper.
// musl's stat and lstat are the old calls of their own name, glibc's are newfstatat.
constexpr std::array kRefused{
#ifdef __NR_open
    __NR_open,
#endif
#ifdef __NR_stat
    __NR_stat,
#endif
#ifdef __NR_lstat
    __NR_lstat,
#endif
    __NR_openat, __NR_openat2,
};

// What starting and ending a process for each file takes on top (musl's fork: the last two).
constexpr std::array kForking{
    __NR_clone,   __NR_set_robust_list, __NR_socketpair, __NR_prctl,           __NR_getppid,
    __NR_seccomp, __NR_wait4,           __NR_kill,       __NR_set_tid_address,
#ifdef __NR_fork
    __NR_fork,
#endif
};

// For the thread of its own that TSan starts again in each forked process.
constexpr std::array kForkingSanitized{__NR_clone3, __NR_rseq, __NR_gettimeofday};

// What starting and ending a worker thread in the same process needs on top (glibc and musl).
constexpr std::array kThreads{
    __NR_set_robust_list,
#ifdef __NR_rseq
    __NR_rseq,
#endif
};

// Exact pthread_create clone flags for glibc and musl; compared across all 64 bits of args[0].
constexpr std::uint32_t kGlibcThreadClone = 0x3d0f00U;
constexpr std::uint32_t kMuslThreadClone = 0x7d0f00U;
static_assert(std::endian::native == std::endian::little);

using Program = std::vector<sock_filter>;

void add(Program& program, std::uint16_t code, std::uint32_t k, std::uint8_t jt = 0,
         std::uint8_t jf = 0) {
    program.push_back(sock_filter{.code = code, .jt = jt, .jf = jf, .k = k});
}

// Loads 32 bits of seccomp_data at offset.
void load(Program& program, std::size_t offset) {
    add(program, BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offset));
}

void ret(Program& program, std::uint32_t action) { add(program, BPF_RET | BPF_K, action); }

Program filter(Unexpected unexpected, Processes processes, Threads threads) {
    const std::uint32_t otherwise =
        unexpected == Unexpected::kill ? SECCOMP_RET_KILL_PROCESS : SECCOMP_RET_TRAP;
    const std::uint32_t refuse = SECCOMP_RET_ERRNO | (EACCES & SECCOMP_RET_DATA);
    Program program;
    // Another architecture's numbers (32-bit or x32 calls): never.
    load(program, offsetof(seccomp_data, arch));
    add(program, BPF_JMP | BPF_JEQ | BPF_K, kArch, 1, 0);
    ret(program, SECCOMP_RET_KILL_PROCESS);
    load(program, offsetof(seccomp_data, nr));
#if defined(__x86_64__)
    add(program, BPF_JMP | BPF_JGE | BPF_K, 0x40000000U /* __X32_SYSCALL_BIT */, 0, 1);
    ret(program, SECCOMP_RET_KILL_PROCESS);
#endif
    const auto allow_each = [&](const auto& numbers) {
        for (const auto number : numbers) {
            add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(number), 0, 1);
            ret(program, SECCOMP_RET_ALLOW);
        }
    };
    allow_each(kAllowed);
    if (processes == Processes::one_a_file) {
        allow_each(kForking);
        if constexpr (kSanitized) {
            allow_each(kForkingSanitized);
        }
    }
    if (threads == Threads::same_process) {
        allow_each(kThreads);
#ifdef __NR_clone3
        // Filters stack with strictest winning, so return ENOSYS in both the outer and narrowed
        // filters to make glibc fall back to clone where flags can be inspected.
        if (!(kSanitized && processes == Processes::one_a_file)) {
            add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(__NR_clone3), 0, 1);
            ret(program, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA));
        }
#endif
        if (processes == Processes::none) {
            add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(__NR_clone), 0, 7);
            load(program, offsetof(seccomp_data, args) + sizeof(std::uint32_t));
            add(program, BPF_JMP | BPF_JEQ | BPF_K, 0U, 0, 4);
            load(program, offsetof(seccomp_data, args));
            add(program, BPF_JMP | BPF_JEQ | BPF_K, kGlibcThreadClone, 1, 0);
            add(program, BPF_JMP | BPF_JEQ | BPF_K, kMuslThreadClone, 0, 1);
            ret(program, SECCOMP_RET_ALLOW);
            ret(program, otherwise);
        }
    }
    if constexpr (kSanitized) {
        allow_each(kAllowedSanitized);
        allow_each(kNeverExecutable);  // the sanitizers' runtimes may map code of their own
    } else {
        // The protection is the third argument; PROT_EXEC is in its low 32 bits.
        for (const auto number : kNeverExecutable) {
            add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(number), 0, 4);
            load(program, offsetof(seccomp_data, args) + (2 * sizeof(std::uint64_t)));
            add(program, BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 0, 1);
            ret(program, otherwise);
            ret(program, SECCOMP_RET_ALLOW);
        }
    }
    for (const auto number : kRefused) {
        add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(number), 0, 1);
        ret(program, refuse);
    }
    // newfstatat only on a descriptor (AT_EMPTY_PATH): glibc's fstat, never a path. The flags
    // are the fourth argument; their low 32 bits are enough.
    add(program, BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(__NR_newfstatat), 0, 4);
    load(program, offsetof(seccomp_data, args) + (3 * sizeof(std::uint64_t)));
    add(program, BPF_JMP | BPF_JSET | BPF_K, AT_EMPTY_PATH, 0, 1);
    ret(program, SECCOMP_RET_ALLOW);
    ret(program, refuse);
    ret(program, otherwise);
    return program;
}

bool install(const Program& program) {
    const sock_fprog fprog{.len = static_cast<unsigned short>(program.size()),
                           .filter = const_cast<sock_filter*>(program.data())};  // NOLINT
    return ::syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &fprog) == 0;
}

// NORDEND_SANDBOX_REPORT: a call the filter does not know is written to stderr and fails with
// ENOSYS, so that a library's new needs show up instead of a dead helper.
void report(int /*signal*/, siginfo_t* info, void* context) {
    constexpr std::string_view prefix = "nordend-preview: system call not allowed: ";
    std::array<char, 80> line{};
    std::ranges::copy(prefix, line.begin());
    char* const digits = line.data() + prefix.size();
    char* end = std::to_chars(digits, line.data() + line.size() - 1, info->si_syscall).ptr;
    *end = '\n';
    // A signal handler cannot do anything about a failed write. The result is kept in a variable
    // because GCC does not let a cast to void silence warn_unused_result (glibc's write has it
    // under _FORTIFY_SOURCE).
    [[maybe_unused]] const ssize_t written =
        ::write(STDERR_FILENO, line.data(), static_cast<std::size_t>(end - line.data() + 1));
    auto* frame = static_cast<ucontext_t*>(context);
#if defined(__x86_64__)
    frame->uc_mcontext.gregs[REG_RAX] = -ENOSYS;
#elif defined(__aarch64__)
    frame->uc_mcontext.regs[0] = static_cast<std::uint64_t>(-ENOSYS);
#endif
}

}  // namespace

int restrict_file_system_and_network() {
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) != 0) {
        return 0;
    }
    const long abi =
        ::syscall(__NR_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) {
        return 0;
    }
    RulesetAttr attr{};
    attr.handled_access_fs =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
    if (abi >= 2) {
        attr.handled_access_fs |= LANDLOCK_ACCESS_FS_REFER;
    }
    if (abi >= 3) {
        attr.handled_access_fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
    if (abi >= 4) {
        attr.handled_access_net = LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP;
    }
    if (abi >= 5) {
        attr.handled_access_fs |= kAccessFsIoctlDev;
    }
    if (abi >= 6) {
        attr.scoped = kScopeAbstractUnixSocket | kScopeSignal;
    }
    // The size the running kernel knows for its ABI: older kernels refuse fields they lack.
    std::size_t size = sizeof(attr);
    if (abi < 4) {
        size = offsetof(RulesetAttr, handled_access_net);
    } else if (abi < 6) {
        size = offsetof(RulesetAttr, scoped);
    }
    const long ruleset = ::syscall(__NR_landlock_create_ruleset, &attr, size, 0);
    if (ruleset < 0) {
        return 0;
    }
    // No rule added: nothing in the file system is reachable.
    const long restricted = ::syscall(__NR_landlock_restrict_self, static_cast<int>(ruleset), 0);
    ::close(static_cast<int>(ruleset));
    return restricted == 0 ? static_cast<int>(abi) : 0;
}

bool narrow_sandbox(Unexpected unexpected, Threads threads) {
    return install(filter(unexpected, Processes::none, threads));
}

SandboxStatus enter_sandbox(Unexpected unexpected, Processes processes, Threads threads) {
    if (threads == Threads::same_process) {
        // Trigger one-time pthread_create setup (rt_sigaction in glibc, membarrier in musl) before
        // installing the filter.
        std::thread{[] {}}.join();
    }
    SandboxStatus status;
    const rlimit no_core{.rlim_cur = 0, .rlim_max = 0};
    const rlimit files{.rlim_cur = kFiles, .rlim_max = kFiles};
    const rlimit space{.rlim_cur = kAddressSpace, .rlim_max = kAddressSpace};
    // The sanitizers reserve terabytes of shadow address space: no limit on it there.
    const bool core_limited = ::setrlimit(RLIMIT_CORE, &no_core) == 0;
    const bool files_limited = ::setrlimit(RLIMIT_NOFILE, &files) == 0;
    const bool space_limited = kSanitized || ::setrlimit(RLIMIT_AS, &space) == 0;
    // RLIMIT_CORE=0 still invokes pipe core_pattern handlers (such as systemd-coredump).
    // PR_SET_DUMPABLE=0 makes the kernel skip core dumping altogether and blocks ptrace and
    // /proc/<pid>/mem from same-user processes; skipped under sanitizers because LeakSanitizer
    // traces itself with ptrace.
    if constexpr (!kSanitized) {
        status.non_dumpable = ::prctl(PR_SET_DUMPABLE, 0UL, 0UL, 0UL, 0UL) == 0 &&
                              ::prctl(PR_GET_DUMPABLE, 0UL, 0UL, 0UL, 0UL) == 0;
    }
    status.limited =
        core_limited && files_limited && space_limited && (kSanitized || status.non_dumpable);
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) != 0) {
        status.error = "no_new_privs: " + std::error_code{errno, std::generic_category()}.message();
        return status;
    }
    status.landlock_abi = restrict_file_system_and_network();
    // READ_IMPLIES_EXEC (setarch -X, inherited from whoever started Nordend) would make the
    // kernel add PROT_EXEC to readable memory behind the filter's back.
    if (const int persona = ::personality(0xffffffff);
        persona != -1 && (persona & READ_IMPLIES_EXEC) != 0) {
        ::personality(static_cast<unsigned long>(persona) & ~unsigned{READ_IMPLIES_EXEC});
    }
    if (unexpected == Unexpected::report) {
        struct sigaction action{};
        action.sa_sigaction = report;
        action.sa_flags = SA_SIGINFO;
        ::sigaction(SIGSYS, &action, nullptr);
    }
    if (!install(filter(unexpected, processes, threads))) {
        status.error = "seccomp: " + std::error_code{errno, std::generic_category()}.message();
        return status;
    }
    status.seccomp = true;
    return status;
}

}  // namespace nordend::isolate
