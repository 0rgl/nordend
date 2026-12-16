#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/platform/dbus/error.hpp"

namespace nordend::platform::dbus {

// Non-blocking D-Bus SASL client state machine: NUL byte, AUTH EXTERNAL <hex-uid>, optional
// NEGOTIATE_UNIX_FD, and BEGIN. Keeps no socket so both Connection and the fuzzer can drive it
// directly on byte chunks.
class Auth {
public:
    static constexpr std::size_t kMaxLineBytes = 16384;
    static constexpr std::size_t kMaxLines = 8;

    enum class State : std::uint8_t {
        awaiting_ok,
        awaiting_unix_fd,
        done,
        failed,
    };

    explicit Auth(std::uint32_t uid, bool negotiate_unix_fd = true,
                  std::string_view expected_guid = {});

    [[nodiscard]] State state() const noexcept { return state_; }

    [[nodiscard]] bool done() const noexcept { return state_ == State::done; }

    [[nodiscard]] bool failed() const noexcept { return state_ == State::failed; }

    [[nodiscard]] bool unix_fds_agreed() const noexcept { return unix_fds_agreed_; }

    [[nodiscard]] std::string_view server_guid() const noexcept { return server_guid_; }

    [[nodiscard]] Error error() const noexcept { return error_; }

    // Unsent bytes for the server; call consume_outgoing() as they are written to the socket.
    [[nodiscard]] std::span<const std::byte> outgoing() const noexcept;
    void consume_outgoing(std::size_t count);

    // Feeds bytes received from the server and returns how many were consumed by authentication.
    // Stops immediately on transitioning to State::done so trailing D-Bus message bytes stay
    // unconsumed for the caller's message framing buffer.
    [[nodiscard]] std::expected<std::size_t, Error> feed(std::span<const std::byte> data);

private:
    std::expected<void, Error> fail(std::string_view reason);
    std::expected<void, Error> handle_line(std::string_view line);
    void queue_text(std::string_view text);

    State state_{State::awaiting_ok};
    bool negotiate_unix_fd_{true};
    bool unix_fds_agreed_{false};
    std::size_t lines_received_{0};
    std::string expected_guid_;
    std::string server_guid_;
    std::string line_;
    std::vector<std::byte> out_;
    std::size_t out_offset_{0};
    Error error_;
};

}  // namespace nordend::platform::dbus
