#include "nordend/fs/checksum.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <format>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "cold_chunks.hpp"
#include "wuffs-v0.4.c"  // NOLINT(bugprone-suspicious-include): a header without WUFFS_IMPLEMENTATION

namespace nordend::fs {
namespace {

constexpr std::size_t kBuffer = std::size_t{256} << 10U;

class File {
public:
    explicit File(const std::filesystem::path& path)
        // O_NONBLOCK: a pipe under this name must not hold the open.
        : fd_{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY)} {}

    ~File() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&&) = delete;
    File& operator=(File&&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_;
};

bool same_time(const timespec& a, const timespec& b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

// The same file with nothing written to it since.
bool untouched(const struct stat& before, const struct stat& after) {
    return before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
           before.st_size == after.st_size && same_time(before.st_mtim, after.st_mtim) &&
           same_time(before.st_ctim, after.st_ctim);
}

Checksum unreadable(int error) {
    return {.sha256 = {},
            .problem = ChecksumProblem::unreadable,
            .error = {error, std::generic_category()}};
}

Checksum refused(ChecksumProblem problem) {
    return {.sha256 = {}, .problem = problem, .error = {}};
}

}  // namespace

struct Sha256::State {
    wuffs_sha256__hasher::unique_ptr hasher = wuffs_sha256__hasher::alloc();
};

Sha256::Sha256() : state_{std::make_unique<State>()} {
    if (!state_->hasher) {
        throw std::bad_alloc{};
    }
    update({});  // wuffs starts with the first one: without any, its sum of nothing is wrong
}

Sha256::~Sha256() = default;

void Sha256::update(std::span<const std::uint8_t> bytes) {
    // wuffs reads only: its slices have no const form.
    wuffs_sha256__hasher__update(
        state_->hasher.get(),
        wuffs_base__make_slice_u8(const_cast<std::uint8_t*>(bytes.data()),  // NOLINT
                                  bytes.size()));
}

Sha256::Digest Sha256::digest() const {
    const wuffs_base__bitvec256 sum =
        wuffs_sha256__hasher__checksum_bitvec256(state_->hasher.get());
    Digest digest{};
    for (std::size_t i = 0; i < digest.size(); ++i) {
        // Four words, the most significant last.
        digest.at(i) = static_cast<std::uint8_t>(sum.elements_u64[3 - (i / 8)] >>
                                                 (56U - (8U * static_cast<unsigned>(i % 8))));
    }
    return digest;
}

Checksum sha256_of(const std::filesystem::path& path, const core::CancelToken& token,
                   std::atomic<std::uint64_t>& read) {
    const File file{path};
    if (file.get() < 0) {
        return unreadable(errno);
    }
    struct stat before{};
    if (::fstat(file.get(), &before) != 0) {
        return unreadable(errno);
    }
    if (!S_ISREG(before.st_mode)) {
        return refused(ChecksumProblem::changed);  // no longer the file that was listed
    }
    const auto size = static_cast<std::uint64_t>(before.st_size);
    const std::vector<bool> cold =
        size >= kDropCacheFrom ? cold_chunks(file.get(), size) : std::vector<bool>{};
    posix_fadvise(file.get(), 0, 0, POSIX_FADV_SEQUENTIAL);

    Sha256 sum;
    std::vector<std::uint8_t> buffer(kBuffer);
    std::uint64_t done = 0;
    std::uint64_t dropped = 0;  // chunks looked at
    for (;;) {
        if (token.cancelled()) {
            return refused(ChecksumProblem::cancelled);
        }
        const ssize_t got = ::read(file.get(), buffer.data(), buffer.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return unreadable(errno);
        }
        if (got == 0) {
            break;
        }
        const auto bytes = static_cast<std::size_t>(got);
        sum.update(std::span{buffer}.first(bytes));
        done += bytes;
        read.store(done, std::memory_order_relaxed);
        if (done > size) {
            return refused(ChecksumProblem::changed);  // it grows, perhaps for ever
        }
        for (; dropped < cold.size() && std::min((dropped + 1) * kCacheChunk, size) <= done;
             ++dropped) {
            if (cold[dropped]) {
                posix_fadvise(file.get(), static_cast<off_t>(dropped * kCacheChunk),
                              static_cast<off_t>(kCacheChunk), POSIX_FADV_DONTNEED);
            }
        }
    }
    struct stat after{};
    struct stat named{};
    if (::fstat(file.get(), &after) != 0) {
        return unreadable(errno);
    }
    if (done != size || !untouched(before, after) || ::stat(path.c_str(), &named) != 0 ||
        !untouched(before, named)) {
        return refused(ChecksumProblem::changed);
    }
    Checksum result;
    for (const std::uint8_t byte : sum.digest()) {
        result.sha256 += std::format("{:02x}", byte);
    }
    return result;
}

}  // namespace nordend::fs
