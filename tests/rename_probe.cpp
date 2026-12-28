#include "rename_probe.hpp"

#include <atomic>
#include <cerrno>
#include <sys/syscall.h>
#include <unistd.h>

// <cstdio> stays out: glibc and musl declare renameat2 there, each with its own exceptions.

namespace {

std::atomic<const nordend::test::RenameProbe*> g_probe{nullptr};

}  // namespace

namespace nordend::test {

RenameProbe::RenameProbe() { g_probe = this; }

RenameProbe::~RenameProbe() { g_probe = nullptr; }

}  // namespace nordend::test

extern "C" int renameat2(int from_dir, const char* from, int to_dir, const char* to,
                         unsigned flags) {
    const nordend::test::RenameProbe* const probe = g_probe;
    if (probe != nullptr && probe->before) {
        if (const int code = probe->before(from, to, flags); code != 0) {
            errno = code;
            return -1;
        }
    }
    const auto done = static_cast<int>(syscall(SYS_renameat2, from_dir, from, to_dir, to, flags));
    const int code = errno;
    if (probe != nullptr && probe->after) {
        probe->after();
    }
    errno = code;
    return done;
}
