#include "nordend/platform/dbus/run_until.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <poll.h>

namespace nordend::platform::dbus {
namespace {

constexpr auto kMaxWait = std::chrono::hours{24};

int poll_timeout_ms(Connection::TimePoint now, Connection::TimePoint wake) noexcept {
    if (wake == Connection::TimePoint::max()) {
        return -1;
    }
    if (wake <= now) {
        return 0;
    }
    const auto remaining = wake - now;
    if (remaining >= kMaxWait) {
        return static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(kMaxWait).count());
    }
    const auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    return static_cast<int>(std::clamp<std::int64_t>(ms, 0, std::numeric_limits<int>::max()));
}

}  // namespace

bool run_until(Connection& connection, const std::function<bool()>& done,
               Connection::TimePoint deadline) {
    const auto is_done = [&done] { return done && done(); };
    if (is_done()) {
        return true;
    }

    while (true) {
        if (connection.lost() || connection.fd() < 0) {
            return is_done();
        }

        const Connection::TimePoint now = Connection::Clock::now();
        if (const std::optional<Connection::TimePoint> next = connection.next_deadline();
            next && *next <= now) {
            connection.on_timeout(now);
            if (is_done()) {
                return true;
            }
            if (connection.lost() || connection.fd() < 0) {
                return false;
            }
        }

        if (now >= deadline) {
            return is_done();
        }

        Connection::TimePoint wake = deadline;
        if (const std::optional<Connection::TimePoint> next = connection.next_deadline();
            next && *next < wake) {
            wake = *next;
        }

        auto mask = static_cast<unsigned>(POLLIN);
        if (connection.wants_write()) {
            mask |= static_cast<unsigned>(POLLOUT);
        }
        pollfd pfd{.fd = connection.fd(), .events = static_cast<short>(mask), .revents = 0};
        const int rc = ::poll(&pfd, 1, poll_timeout_ms(now, wake));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return is_done();
        }

        if (rc > 0) {
            const auto revents = static_cast<unsigned>(pfd.revents);
            if ((revents & static_cast<unsigned>(POLLOUT)) != 0U) {
                connection.on_writable();
                if (is_done()) {
                    return true;
                }
                if (connection.lost()) {
                    return false;
                }
            }
            const unsigned read_mask =
                static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) |
                static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLNVAL);
            if ((revents & read_mask) != 0U) {
                connection.on_readable();
                if (is_done()) {
                    return true;
                }
                if (connection.lost()) {
                    return false;
                }
            }
        }

        const Connection::TimePoint after = Connection::Clock::now();
        if (const std::optional<Connection::TimePoint> next = connection.next_deadline();
            next && *next <= after) {
            connection.on_timeout(after);
            if (is_done()) {
                return true;
            }
            if (connection.lost()) {
                return false;
            }
        }
    }
}

}  // namespace nordend::platform::dbus
