#pragma once

#include <span>
#include <string_view>
#include <sys/types.h>
#include <system_error>

// Starting a program with nothing of Nordend's but what it is given: the descriptors listed,
// every other one closed, an empty signal mask and default signal dispositions.
namespace nordend::core {

// The child's descriptor target: a copy of the parent's source, or /dev/null when source is -1.
// Read-only /dev/null for 0, write-only for the others.
struct ChildFd {
    int target{-1};
    int source{-1};
};

struct SpawnOptions {
    const char* program{nullptr};  // a path, or a name looked up in PATH when search_path is set
    char* const* argv{nullptr};    // NULL-terminated
    char* const* envp{nullptr};    // NULL-terminated
    // Set up in order. 0 to 2 when not listed are inherited; from 3 on, every descriptor that
    // is not a target is closed.
    std::span<const ChildFd> fds{};  // NOLINT(readability-redundant-member-init): for GCC's
                                     // -Wmissing-field-initializers
    const char* directory{nullptr};
    bool search_path{false};
    bool new_session{false};
    bool pidfd{false};  // Child::pidfd instead of Child::pid
};

// The pidfd is close-on-exec and the caller's to close.
struct Child {
    pid_t pid{-1};
    int pidfd{-1};
};

// glibc's posix_spawn where it has what this needs (closefrom, pidfd_spawn), spawn_clone
// elsewhere (musl).
std::error_code spawn(const SpawnOptions& options, Child& child);

// As posix_spawn does it: clone with CLONE_VM and CLONE_VFORK on a stack of its own, only system
// calls in the child, close_range for the rest. Any libc, Linux 5.9 or later.
std::error_code spawn_clone(const SpawnOptions& options, Child& child);

// Sets an environment variable for this process only (call while single-threaded, like setenv):
// children started via spawn() or spawn_clone() do not inherit the change regardless of how their
// envp was built — if the variable was absent before, it is omitted from their environment; if it
// was already set, they keep its previous value. Returns true when the variable was absent before
// and was set.
bool set_process_only_env(std::string_view name, std::string_view value);

// Drops overrides recorded by set_process_only_env() without modifying environ (for tests).
void clear_process_only_env();

}  // namespace nordend::core
