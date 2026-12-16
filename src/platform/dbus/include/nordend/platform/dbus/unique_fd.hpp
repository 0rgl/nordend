#pragma once

#include <cerrno>
#include <expected>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

#include "nordend/platform/dbus/error.hpp"

namespace nordend::platform::dbus {

// Owns a POSIX file descriptor and closes it on destruction.
class UniqueFd {
public:
    UniqueFd() noexcept = default;

    explicit UniqueFd(int fd) noexcept : fd_{fd} {}

    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }

    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

    // Duplicates `fd` with FD_CLOEXEC so an outgoing message can outlive the caller's handle.
    [[nodiscard]] static std::expected<UniqueFd, Error> duplicate(int fd) noexcept {
        if (fd < 0) {
            return std::unexpected(Error{"invalid file descriptor"});
        }
        int copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        while (copy < 0 && errno == EINTR) {
            copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        }
        if (copy < 0) {
            return std::unexpected(Error{"failed to duplicate file descriptor"});
        }
        return UniqueFd{copy};
    }

private:
    int fd_{-1};
};

}  // namespace nordend::platform::dbus
