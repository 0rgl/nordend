#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/secret.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/auth.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform::dbus {

namespace wire {
class HeaderFdScanner;
}

// An incoming D-Bus message owning its backing byte buffer and received Unix file descriptors.
// Move-only: `view` points into `bytes`, whose heap buffer address stays stable across moves.
struct ReceivedMessage {
    std::vector<std::byte> bytes;
    std::vector<UniqueFd> fds;
    MessageView view;

    ReceivedMessage() = default;
    ~ReceivedMessage() = default;
    ReceivedMessage(const ReceivedMessage&) = delete;
    ReceivedMessage& operator=(const ReceivedMessage&) = delete;
    ReceivedMessage(ReceivedMessage&&) noexcept = default;
    ReceivedMessage& operator=(ReceivedMessage&&) noexcept = default;

    [[nodiscard]] const Header& header() const noexcept { return view.header; }

    [[nodiscard]] Reader reader(const Limits& limits = {}) const { return view.reader(limits); }
};

enum class CallErrorKind : std::uint8_t {
    remote,        // peer replied with a D-Bus ERROR message
    timeout,       // deadline elapsed before a matching reply arrived
    disconnected,  // connection closed or failed before a reply arrived
    protocol,      // local failure building, queuing, or negotiating the call
};

struct CallError {
    CallErrorKind kind{CallErrorKind::protocol};
    // D-Bus error name (e.g. "org.freedesktop.DBus.Error.UnknownMethod") when kind == remote.
    std::string name;
    // First string argument of a remote ERROR reply, or a local diagnostic reason.
    std::string message;
};

struct CallParams {
    std::string_view destination;
    std::string_view path;
    std::string_view interface;
    std::string_view member;
    std::uint8_t flags{0};
    // Zero uses ConnectionOptions::default_call_timeout.
    std::chrono::milliseconds timeout{0};
};

struct ConnectionOptions {
    Limits limits{};
    std::size_t max_outgoing_bytes{std::size_t{32} << 20U};
    std::size_t max_outgoing_messages{256};
    std::size_t max_pending_calls{256};
    std::chrono::milliseconds handshake_timeout{std::chrono::seconds{10}};
    std::chrono::milliseconds default_call_timeout{std::chrono::seconds{25}};
    bool negotiate_unix_fd{true};
    bool send_hello{true};
};

// Non-blocking D-Bus connection driven externally by an event loop or a test harness.
// Keeps no event loop or thread of its own: the owner watches fd() for readability (and
// writability while wants_write() is true), calls on_readable()/on_writable(), and invokes
// on_timeout() when next_deadline() elapses.
class Connection {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using CallId = std::uint32_t;
    using SignalId = std::uint64_t;
    using CallCallback = std::function<void(std::expected<ReceivedMessage, CallError>)>;
    using SignalCallback = std::function<void(const ReceivedMessage&)>;
    using MethodCallCallback = std::function<void(ReceivedMessage)>;
    using ReadyCallback = std::function<void()>;
    using LostCallback = std::function<void(Error)>;

    enum class State : std::uint8_t {
        connecting,
        authenticating,
        hello,
        ready,
        lost,
    };

    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;

    // Opens a non-blocking AF_UNIX stream socket and initiates connect() + SASL EXTERNAL + Hello.
    [[nodiscard]] static std::expected<std::unique_ptr<Connection>, Error> connect(
        const Address& address, const ConnectionOptions& options = {});

    // Adopts an already-connected AF_UNIX socket (for tests with socketpair()).
    [[nodiscard]] static std::expected<std::unique_ptr<Connection>, Error> from_fd(
        UniqueFd fd, const ConnectionOptions& options = {}, std::string_view expected_guid = {});

    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    [[nodiscard]] State state() const noexcept { return state_; }

    [[nodiscard]] bool ready() const noexcept { return state_ == State::ready; }

    [[nodiscard]] bool lost() const noexcept { return state_ == State::lost; }

    [[nodiscard]] std::string_view unique_name() const noexcept { return unique_name_; }

    [[nodiscard]] bool unix_fds_agreed() const noexcept { return auth_.unix_fds_agreed(); }

    [[nodiscard]] Error last_error() const noexcept { return last_error_; }

    // True while connecting asynchronously or while outgoing auth/message bytes are queued.
    [[nodiscard]] bool wants_write() const noexcept;

    // Drives socket I/O without blocking. Safe to call after the connection is lost (no-op).
    void on_readable();
    void on_writable();

    // Earliest active deadline (handshake or pending call), or nullopt if none is active.
    [[nodiscard]] std::optional<TimePoint> next_deadline() const noexcept;

    // Expires handshake or pending calls whose deadline <= now.
    void on_timeout(TimePoint now = Clock::now());

    // Sends a METHOD_CALL expecting a reply; calls made before State::ready are queued until Hello
    // completes. Returns the non-zero D-Bus serial for cancel_call().
    [[nodiscard]] std::expected<CallId, Error> call(const CallParams& params, const Writer& body,
                                                    CallCallback on_reply);
    [[nodiscard]] std::expected<CallId, Error> call(const CallParams& params,
                                                    CallCallback on_reply);

    // Cancels a pending call without invoking its callback. Returns true if it was still pending.
    bool cancel_call(CallId id);

    // Encodes and queues a raw D-Bus message (e.g. METHOD_RETURN, ERROR, SIGNAL, or no-reply call).
    // Assigns a non-zero serial when header.serial == 0. Returns the serial used.
    [[nodiscard]] std::expected<std::uint32_t, Error> send(const Header& header,
                                                           const Writer& body);
    [[nodiscard]] std::expected<std::uint32_t, Error> send(const Header& header);

    // Subscribes to signals matching `rule` via org.freedesktop.DBus.AddMatch and verifies incoming
    // signals locally before invoking `handler`.
    [[nodiscard]] std::expected<SignalId, Error> add_match(MatchRule rule, SignalCallback handler,
                                                           CallCallback on_added = {});

    // Stops local delivery immediately and sends org.freedesktop.DBus.RemoveMatch if connected.
    void remove_match(SignalId id);

    void set_ready_handler(ReadyCallback handler) { ready_handler_ = std::move(handler); }

    void set_lost_handler(LostCallback handler) { lost_handler_ = std::move(handler); }

    void set_method_call_handler(MethodCallCallback handler) {
        method_call_handler_ = std::move(handler);
    }

    // Closes the connection and transitions it to State::lost, notifying pending calls once.
    void close();

private:
    struct OutgoingMessage {
        core::WipedVector<std::byte> bytes;
        std::vector<UniqueFd> fds;
        std::size_t sent{0};
        CallId call_id{0};
    };

    enum class FrameState : std::uint8_t {
        prefix,
        header,
        body,
        skip_header,
        skip,
    };

    struct IncomingFd {
        std::uint64_t batch_end{0};
        UniqueFd fd;
    };

    struct PendingCall {
        std::string destination;
        TimePoint deadline;
        CallCallback callback;
    };

    struct SignalSubscription {
        SignalId id{0};
        MatchRule rule;
        std::string rule_text;
        SignalCallback callback;
    };

    Connection(UniqueFd fd, bool connected, const ConnectionOptions& options,
               std::string_view expected_guid);

    void start_auth();
    void drain_auth_outgoing();
    void complete_connect();
    void finish_auth();
    void flush_deferred();
    void flush_outgoing();
    void feed_messages(std::span<const std::byte> data, std::vector<UniqueFd> fds);
    void reset_incoming_frame() noexcept;
    void queue_incoming_fds(std::vector<UniqueFd> fds, std::uint64_t batch_end);
    void discard_incoming_fds(std::size_t count) noexcept;
    [[nodiscard]] bool take_incoming_fds(std::size_t count, std::vector<UniqueFd>& out);
    [[nodiscard]] bool check_orphaned_fds();
    [[nodiscard]] std::size_t max_open_queued_fds() const noexcept;
    void finish_skipped_message();
    void handle_complete_message(std::vector<std::byte> raw);
    void dispatch_message(ReceivedMessage message);
    void handle_hello_reply(const ReceivedMessage& message);
    void handle_reply(ReceivedMessage message);
    void handle_signal(const ReceivedMessage& message);
    void handle_method_call(ReceivedMessage message);
    void fail_connection(std::string_view reason);

    [[nodiscard]] CallId allocate_serial();
    void drop_unsent_call(CallId id) noexcept;
    [[nodiscard]] std::size_t queued_message_count() const noexcept;
    [[nodiscard]] std::expected<OutgoingMessage, Error> prepare_outgoing(const Header& header,
                                                                         const Writer& body,
                                                                         CallId call_id);
    [[nodiscard]] std::expected<void, Error> enqueue_message(OutgoingMessage item);

    UniqueFd fd_;
    ConnectionOptions options_;
    Auth auth_;
    State state_{State::connecting};
    Error last_error_;
    std::string unique_name_;
    TimePoint handshake_deadline_{TimePoint::max()};

    // Raw auth bytes written before any D-Bus message.
    std::vector<std::byte> raw_out_;
    std::size_t raw_out_offset_{0};

    // Framed D-Bus messages ready to send, and user messages waiting for Hello to finish.
    std::deque<OutgoingMessage> out_queue_;
    std::deque<OutgoingMessage> deferred_out_;
    std::size_t outgoing_bytes_{0};

    // Incoming message framing: framed against the spec maxima; messages above our limits are
    // skipped streaming (including header UNIX_FDS scanning) without buffering their payload.
    FrameState in_state_{FrameState::prefix};
    std::array<std::byte, kHeaderPrefixBytes> in_prefix_{};
    std::size_t in_prefix_len_{0};
    std::size_t in_header_end_{0};
    std::size_t in_expected_size_{0};
    std::size_t in_skip_fields_remaining_{0};
    std::size_t in_skip_bytes_remaining_{0};
    std::size_t in_skip_fds_remaining_{0};
    bool in_skip_fds_known_{false};
    std::unique_ptr<wire::HeaderFdScanner> in_header_scanner_;
    std::vector<std::byte> in_msg_;
    std::uint64_t in_stream_received_{0};
    std::uint64_t in_stream_consumed_{0};
    std::deque<IncomingFd> in_fds_;
    std::size_t in_open_fds_{0};

    CallId next_serial_{2};
    SignalId next_signal_id_{1};
    std::map<CallId, PendingCall> pending_calls_;
    std::vector<SignalSubscription> subscriptions_;

    ReadyCallback ready_handler_;
    LostCallback lost_handler_;
    MethodCallCallback method_call_handler_;
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform::dbus
