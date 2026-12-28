#pragma once

#include <cstddef>
#include <cstdint>
#include <linux/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace nordend::fs {

// Files from this size leave the page cache as they are read or copied, a chunk at a time.
inline constexpr std::uint64_t kDropCacheFrom = std::uint64_t{64} << 20U;
inline constexpr std::size_t kCacheChunk = std::size_t{8} << 20U;

// For each chunk of the file, true when none of it is cached. Ask before anything is read:
// readahead fills the next chunk early. Empty when the kernel does not say (cachestat came in
// Linux 6.5, and answers for one's own files only).
inline std::vector<bool> cold_chunks([[maybe_unused]] int file,
                                     [[maybe_unused]] std::uint64_t size) {
    std::vector<bool> cold;
#ifdef __NR_cachestat
    for (std::uint64_t offset = 0; offset < size; offset += kCacheChunk) {
        cachestat_range range{.off = offset, .len = kCacheChunk};
        struct cachestat stat{};
        if (syscall(__NR_cachestat, file, &range, &stat, 0) != 0) {
            return {};
        }
        cold.push_back(stat.nr_cache == 0);
    }
#endif
    return cold;
}

}  // namespace nordend::fs
