#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>

#include "nordend/core/worker_pool.hpp"

namespace nordend::fs {

// SHA-256 (FIPS 180-4) of bytes given in pieces.
class Sha256 {
public:
    using Digest = std::array<std::uint8_t, 32>;

    Sha256();
    ~Sha256();

    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    Sha256(Sha256&&) = delete;
    Sha256& operator=(Sha256&&) = delete;

    void update(std::span<const std::uint8_t> bytes);

    // Of everything given so far.
    [[nodiscard]] Digest digest() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

enum class ChecksumProblem : std::uint8_t {
    none,
    cancelled,
    changed,     // written to or replaced while it was read, or not a regular file any more
    unreadable,  // error says why
};

struct Checksum {
    std::string sha256;  // 64 hexadecimal digits; empty with a problem
    ChecksumProblem problem{ChecksumProblem::none};
    std::error_code error;
};

// Reads the whole of one regular file (through a link, its target); read counts the bytes as they
// come. The token is looked at between reads. A large file leaves no pages in the cache that were
// not there before. Blocks on a dead share: never on the loop thread or the pool.
[[nodiscard]] Checksum sha256_of(const std::filesystem::path& path, const core::CancelToken& token,
                                 std::atomic<std::uint64_t>& read);

}  // namespace nordend::fs
