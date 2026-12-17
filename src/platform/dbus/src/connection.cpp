#include "nordend/platform/dbus/connection.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

#include "nordend/platform/dbus/names.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr Connection::CallId kHelloSerial = 1;
constexpr std::size_t kReadChunkBytes = 16384;
// Linux limits a single SCM_RIGHTS control message to SCM_MAX_FD (253); 256 fits any kernel batch
// on receive while outgoing messages stay within the kernel's SCM_MAX_FD cap.
constexpr std::size_t kMaxKernelFds = 253;
constexpr std::size_t kMaxCmsgFds = 256;
constexpr std::size_t kMaxInitialReserveBytes = 65536;
constexpr std::size_t kMaxQueuedFdEntries = 4096;
constexpr std::chrono::milliseconds kMaxTimeout = std::chrono::hours{24 * 365};

Connection::TimePoint safe_deadline(Connection::TimePoint now,
                                    std::chrono::milliseconds timeout) noexcept {
    if (timeout <= std::chrono::milliseconds{0}) {
        return now;
    }
    const std::chrono::milliseconds clamped = std::min(timeout, kMaxTimeout);
    return now + clamped;
}

// musl's CMSG_NXTHDR compares a pointer difference with a size.
cmsghdr* next_cmsg_header(msghdr* message, cmsghdr* header) noexcept {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
    return CMSG_NXTHDR(message, header);
#pragma GCC diagnostic pop
}

bool reply_sender_matches(std::string_view destination, std::string_view sender, MessageType type,
                          bool bus_connection) noexcept {
    if (destination.empty()) {
        return !bus_connection;
    }
    if (destination == kBusService) {
        return sender == kBusService;
    }
    if (destination.starts_with(':')) {
        if (sender == destination) {
            return true;
        }
        // The bus daemon synthesizes ERROR replies (e.g. ServiceUnknown, NoReply) as itself.
        return type == MessageType::error && sender == kBusService;
    }
    // Well-known destination: the bus rewrites the peer's sender to its unique name.
    if (sender == destination || sender.starts_with(':')) {
        return true;
    }
    return type == MessageType::error && sender == kBusService;
}

std::string extract_error_text(const ReceivedMessage& message, const Limits& limits) {
    if (message.view.header.signature.empty() || message.view.header.signature.front() != 's') {
        return {};
    }
    Reader reader = message.reader(limits);
    const std::expected<std::string_view, Error> text = reader.string();
    if (!text) {
        return {};
    }
    return std::string{*text};
}

}  // namespace

Connection::Connection(UniqueFd fd, bool connected, const ConnectionOptions& options,
                       std::string_view expected_guid)
    : fd_{std::move(fd)},
      options_{options},
      auth_{static_cast<std::uint32_t>(::geteuid()), options.negotiate_unix_fd, expected_guid},
      state_{connected ? State::authenticating : State::connecting},
      handshake_deadline_{safe_deadline(Clock::now(), options.handshake_timeout)} {
    if (connected) {
        start_auth();
    }
}

Connection::~Connection() { *alive_ = false; }

std::expected<std::unique_ptr<Connection>, Error> Connection::connect(
    const Address& address, const ConnectionOptions& options) {
    sockaddr_un sock_addr{};
    sock_addr.sun_family = AF_UNIX;
    socklen_t sock_len = 0;

    if (address.kind == AddressKind::unix_path) {
        if (address.target.empty() || address.target.size() >= sizeof(sock_addr.sun_path) ||
            address.target.contains('\0')) {
            return std::unexpected(Error{"invalid unix socket path"});
        }
        std::memcpy(sock_addr.sun_path, address.target.data(), address.target.size());
        sock_len =
            static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + address.target.size() + 1U);
    } else {
        if (address.target.empty() || address.target.size() > sizeof(sock_addr.sun_path) - 1U) {
            return std::unexpected(Error{"invalid unix abstract socket name"});
        }
        sock_addr.sun_path[0] = '\0';
        std::memcpy(sock_addr.sun_path + 1, address.target.data(), address.target.size());
        sock_len =
            static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1U + address.target.size());
    }

    const int type =
        static_cast<int>(static_cast<unsigned>(SOCK_STREAM) | static_cast<unsigned>(SOCK_CLOEXEC) |
                         static_cast<unsigned>(SOCK_NONBLOCK));
    UniqueFd fd{::socket(AF_UNIX, type, 0)};
    if (!fd) {
        return std::unexpected(Error{"failed to create unix socket"});
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX connect() takes sockaddr*
    const auto* peer = reinterpret_cast<const sockaddr*>(&sock_addr);
    const int rc = ::connect(fd.get(), peer, sock_len);
    bool connected = false;
    if (rc == 0) {
        connected = true;
    } else if (errno == EINPROGRESS || errno == EINTR) {
        // On Linux, AF_UNIX EAGAIN means the listen backlog is full and the socket remains
        // unconnected, so only EINPROGRESS/EINTR enter State::connecting.
        connected = false;
    } else {
        return std::unexpected(Error{"failed to connect to D-Bus socket"});
    }

    return std::unique_ptr<Connection>{
        new Connection{std::move(fd), connected, options, address.guid}};
}

std::expected<std::unique_ptr<Connection>, Error> Connection::from_fd(
    UniqueFd fd, const ConnectionOptions& options, std::string_view expected_guid) {
    if (!fd) {
        return std::unexpected(Error{"invalid socket descriptor"});
    }
    const int flags = ::fcntl(fd.get(), F_GETFL, 0);
    if (flags < 0) {
        return std::unexpected(Error{"failed to query socket flags"});
    }
    const int nonblock =
        static_cast<int>(static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK));
    if (nonblock != flags && ::fcntl(fd.get(), F_SETFL, nonblock) < 0) {
        return std::unexpected(Error{"failed to set socket non-blocking"});
    }
    return std::unique_ptr<Connection>{new Connection{std::move(fd), true, options, expected_guid}};
}

bool Connection::wants_write() const noexcept {
    if (state_ == State::lost) {
        return false;
    }
    if (state_ == State::connecting) {
        return true;
    }
    return raw_out_offset_ < raw_out_.size() || !out_queue_.empty();
}

void Connection::on_writable() {
    if (state_ == State::lost) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;
    if (state_ == State::connecting) {
        complete_connect();
        if (!*alive || state_ == State::lost) {
            return;
        }
    }
    flush_outgoing();
}

void Connection::on_readable() {
    if (state_ == State::lost) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;
    if (state_ == State::connecting) {
        complete_connect();
        if (!*alive || state_ == State::lost) {
            return;
        }
        flush_outgoing();
        if (!*alive || state_ == State::lost) {
            return;
        }
    }

    std::array<std::byte, kReadChunkBytes> buffer{};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * kMaxCmsgFds)> control{};

    while (state_ != State::lost) {
        iovec part{.iov_base = buffer.data(), .iov_len = buffer.size()};
        msghdr msg{};
        msg.msg_iov = &part;
        msg.msg_iovlen = 1;
        msg.msg_control = control.data();
        msg.msg_controllen = static_cast<decltype(msg.msg_controllen)>(control.size());

        const int recv_flags = static_cast<int>(static_cast<unsigned>(MSG_CMSG_CLOEXEC) |
                                                static_cast<unsigned>(MSG_DONTWAIT));
        const ssize_t got = ::recvmsg(fd_.get(), &msg, recv_flags);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            fail_connection("socket read failed");
            return;
        }

        // Capture every descriptor in UniqueFd immediately so no error path can leak one.
        std::vector<UniqueFd> received_fds;
        for (cmsghdr* hdr = CMSG_FIRSTHDR(&msg); hdr != nullptr;
             hdr = next_cmsg_header(&msg, hdr)) {
            if (hdr->cmsg_level != SOL_SOCKET || hdr->cmsg_type != SCM_RIGHTS) {
                continue;
            }
            const auto cmsg_len = static_cast<std::size_t>(hdr->cmsg_len);
            const auto header_len = static_cast<std::size_t>(CMSG_LEN(0));
            if (cmsg_len < header_len) {
                continue;
            }
            const std::size_t count = (cmsg_len - header_len) / sizeof(int);
            received_fds.reserve(received_fds.size() + count);
            for (std::size_t i = 0; i < count; ++i) {
                int raw_fd = -1;
                std::memcpy(&raw_fd, CMSG_DATA(hdr) + (i * sizeof(int)), sizeof(int));
                received_fds.emplace_back(raw_fd);
            }
        }

        if (got == 0) {
            received_fds.clear();
            fail_connection("peer closed connection");
            return;
        }
        if ((static_cast<unsigned>(msg.msg_flags) & static_cast<unsigned>(MSG_CTRUNC)) != 0U) {
            received_fds.clear();
            fail_connection("ancillary data truncated");
            return;
        }

        const std::span<const std::byte> chunk{buffer.data(), static_cast<std::size_t>(got)};

        if (state_ == State::authenticating) {
            const std::expected<std::size_t, Error> consumed = auth_.feed(chunk);
            if (!consumed) {
                received_fds.clear();
                fail_connection(consumed.error().reason);
                return;
            }
            drain_auth_outgoing();

            if (!auth_.done()) {
                if (!received_fds.empty()) {
                    received_fds.clear();
                    fail_connection("unexpected file descriptors during authentication");
                    return;
                }
                flush_outgoing();
                if (!*alive || state_ == State::lost) {
                    return;
                }
                continue;
            }

            const std::span<const std::byte> tail = chunk.subspan(*consumed);
            if (!received_fds.empty() && (tail.empty() || !auth_.unix_fds_agreed())) {
                received_fds.clear();
                fail_connection("unexpected file descriptors during authentication");
                return;
            }
            finish_auth();
            if (!*alive || state_ == State::lost) {
                return;
            }
            flush_outgoing();
            if (!*alive || state_ == State::lost) {
                return;
            }
            if (!tail.empty()) {
                feed_messages(tail, std::move(received_fds));
                if (!*alive || state_ == State::lost) {
                    return;
                }
            }
            continue;
        }

        if (!received_fds.empty() && !auth_.unix_fds_agreed()) {
            received_fds.clear();
            fail_connection("received file descriptors without negotiation");
            return;
        }
        feed_messages(chunk, std::move(received_fds));
        if (!*alive || state_ == State::lost) {
            return;
        }
    }
}

std::optional<Connection::TimePoint> Connection::next_deadline() const noexcept {
    if (state_ == State::lost) {
        return std::nullopt;
    }
    TimePoint earliest = TimePoint::max();
    if (state_ != State::ready && handshake_deadline_ < earliest) {
        earliest = handshake_deadline_;
    }
    for (const auto& [serial, pending] : pending_calls_) {
        if (pending.deadline < earliest) {
            earliest = pending.deadline;
        }
    }
    if (earliest == TimePoint::max()) {
        return std::nullopt;
    }
    return earliest;
}

void Connection::on_timeout(TimePoint now) {
    if (state_ == State::lost) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;

    if (state_ != State::ready && now >= handshake_deadline_) {
        fail_connection("handshake timed out");
        return;
    }

    std::vector<CallId> expired_ids;
    for (const auto& [serial, entry] : pending_calls_) {
        if (entry.deadline <= now) {
            expired_ids.push_back(serial);
        }
    }

    for (const CallId id : expired_ids) {
        const auto it = pending_calls_.find(id);
        if (it == pending_calls_.end()) {
            continue;  // cancelled or notified via fail_connection() by an earlier callback
        }
        CallCallback callback = std::move(it->second.callback);
        pending_calls_.erase(it);
        drop_unsent_call(id);
        if (callback) {
            callback(std::unexpected(CallError{
                .kind = CallErrorKind::timeout, .name = {}, .message = "call timed out"}));
            if (!*alive) {
                return;
            }
        }
    }
}

std::expected<Connection::CallId, Error> Connection::call(const CallParams& params,
                                                          const Writer& body,
                                                          CallCallback on_reply) {
    if (state_ == State::lost) {
        return std::unexpected(Error{"connection is lost"});
    }
    if ((params.flags & kNoReplyExpected) != 0U) {
        return std::unexpected(Error{"call cannot set no-reply flag"});
    }
    if (params.timeout.count() < 0) {
        return std::unexpected(Error{"negative call timeout"});
    }
    if (options_.send_hello && params.destination.empty()) {
        return std::unexpected(Error{"call destination is empty"});
    }
    if (pending_calls_.size() >= options_.max_pending_calls) {
        return std::unexpected(Error{"too many pending calls"});
    }

    const CallId serial = allocate_serial();
    Header header{};
    header.type = MessageType::method_call;
    header.flags = params.flags;
    header.serial = serial;
    header.destination = params.destination;
    header.path = params.path;
    header.interface = params.interface;
    header.member = params.member;

    std::expected<OutgoingMessage, Error> prepared = prepare_outgoing(header, body, serial);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }

    const std::chrono::milliseconds timeout =
        params.timeout.count() > 0 ? params.timeout : options_.default_call_timeout;
    const TimePoint deadline = safe_deadline(Clock::now(), timeout);

    if (const std::expected<void, Error> queued = enqueue_message(std::move(*prepared)); !queued) {
        return std::unexpected(queued.error());
    }

    pending_calls_.emplace(serial, PendingCall{.destination = std::string{params.destination},
                                               .deadline = deadline,
                                               .callback = std::move(on_reply)});
    return serial;
}

std::expected<Connection::CallId, Error> Connection::call(const CallParams& params,
                                                          CallCallback on_reply) {
    const Writer empty{options_.limits};
    return call(params, empty, std::move(on_reply));
}

bool Connection::cancel_call(CallId id) {
    if (pending_calls_.erase(id) == 0) {
        return false;
    }
    drop_unsent_call(id);
    return true;
}

std::expected<std::uint32_t, Error> Connection::send(const Header& header, const Writer& body) {
    if (state_ == State::lost) {
        return std::unexpected(Error{"connection is lost"});
    }
    Header outgoing = header;
    if (outgoing.serial == 0) {
        outgoing.serial = allocate_serial();
    }
    std::expected<OutgoingMessage, Error> prepared = prepare_outgoing(outgoing, body, 0);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }
    if (const std::expected<void, Error> queued = enqueue_message(std::move(*prepared)); !queued) {
        return std::unexpected(queued.error());
    }
    return outgoing.serial;
}

std::expected<std::uint32_t, Error> Connection::send(const Header& header) {
    const Writer empty{options_.limits};
    return send(header, empty);
}

std::expected<Connection::SignalId, Error> Connection::add_match(MatchRule rule,
                                                                 SignalCallback handler,
                                                                 CallCallback on_added) {
    if (state_ == State::lost) {
        return std::unexpected(Error{"connection is lost"});
    }
    const std::expected<std::string, Error> formatted = format_match_rule(rule);
    if (!formatted) {
        return std::unexpected(formatted.error());
    }

    if (options_.send_hello) {
        Writer body{options_.limits};
        if (const auto ok = body.string(*formatted); !ok) {
            return std::unexpected(ok.error());
        }
        const CallParams params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "AddMatch",
        };
        const std::expected<CallId, Error> sent = call(params, body, std::move(on_added));
        if (!sent) {
            return std::unexpected(sent.error());
        }
    }

    const SignalId id = next_signal_id_++;
    subscriptions_.push_back(SignalSubscription{.id = id,
                                                .rule = std::move(rule),
                                                .rule_text = *formatted,
                                                .callback = std::move(handler)});
    return id;
}

void Connection::remove_match(SignalId id) {
    const auto it = std::ranges::find(subscriptions_, id, &SignalSubscription::id);
    if (it == subscriptions_.end()) {
        return;
    }
    const std::string rule_text = std::move(it->rule_text);
    subscriptions_.erase(it);

    if (state_ == State::lost || !options_.send_hello) {
        return;
    }
    Writer body{options_.limits};
    if (!body.string(rule_text)) {
        return;
    }
    Header header{};
    header.type = MessageType::method_call;
    header.flags = kNoReplyExpected;
    header.destination = kBusService;
    header.path = kBusPath;
    header.interface = kBusService;
    header.member = "RemoveMatch";
    [[maybe_unused]] const auto sent = send(header, body);
}

void Connection::close() { fail_connection("connection closed"); }

void Connection::start_auth() {
    state_ = State::authenticating;
    drain_auth_outgoing();
}

void Connection::drain_auth_outgoing() {
    const std::span<const std::byte> pending = auth_.outgoing();
    if (pending.empty()) {
        return;
    }
    if (raw_out_offset_ == raw_out_.size()) {
        raw_out_.clear();
        raw_out_offset_ = 0;
    }
    const std::size_t old_size = raw_out_.size();
    raw_out_.resize(old_size + pending.size());
    std::memcpy(raw_out_.data() + old_size, pending.data(), pending.size());
    auth_.consume_outgoing(pending.size());
}

void Connection::complete_connect() {
    int socket_error = 0;
    socklen_t len = sizeof(socket_error);
    if (::getsockopt(fd_.get(), SOL_SOCKET, SO_ERROR, &socket_error, &len) < 0 ||
        socket_error != 0) {
        fail_connection("socket connect failed");
        return;
    }
    start_auth();
}

void Connection::finish_auth() {
    const std::shared_ptr<bool> alive = alive_;
    if (!options_.send_hello) {
        state_ = State::ready;
        handshake_deadline_ = TimePoint::max();
        flush_deferred();
        if (!*alive || state_ != State::ready) {
            return;
        }
        if (ready_handler_) {
            ReadyCallback on_ready = std::move(ready_handler_);
            ready_handler_ = {};
            on_ready();
        }
        return;
    }

    Header hello{};
    hello.type = MessageType::method_call;
    hello.serial = kHelloSerial;
    hello.destination = kBusService;
    hello.path = kBusPath;
    hello.interface = kBusService;
    hello.member = "Hello";
    std::expected<Message, Error> built = build_message(hello, options_.limits);
    if (!built) {
        fail_connection(built.error().reason);
        return;
    }
    OutgoingMessage item;
    item.bytes = std::move(built->bytes);
    outgoing_bytes_ += item.bytes.size();
    out_queue_.push_back(std::move(item));
    state_ = State::hello;
}

void Connection::flush_deferred() {
    const std::shared_ptr<bool> alive = alive_;
    std::vector<CallId> rejected_ids;

    while (!deferred_out_.empty()) {
        OutgoingMessage item = std::move(deferred_out_.front());
        deferred_out_.pop_front();

        if (item.call_id != 0 && !pending_calls_.contains(item.call_id)) {
            outgoing_bytes_ -= item.bytes.size();
            continue;
        }
        if (!item.fds.empty() && !auth_.unix_fds_agreed()) {
            outgoing_bytes_ -= item.bytes.size();
            if (item.call_id != 0 && pending_calls_.contains(item.call_id)) {
                rejected_ids.push_back(item.call_id);
            }
            continue;
        }
        out_queue_.push_back(std::move(item));
    }

    for (const CallId id : rejected_ids) {
        const auto it = pending_calls_.find(id);
        if (it == pending_calls_.end()) {
            continue;
        }
        CallCallback callback = std::move(it->second.callback);
        pending_calls_.erase(it);
        if (callback) {
            callback(std::unexpected(CallError{
                .kind = CallErrorKind::protocol,
                .name = {},
                .message = "unix file descriptors were not negotiated",
            }));
            if (!*alive) {
                return;
            }
        }
    }
}

void Connection::flush_outgoing() {
    const int send_flags =
        static_cast<int>(static_cast<unsigned>(MSG_NOSIGNAL) | static_cast<unsigned>(MSG_DONTWAIT));

    while (raw_out_offset_ < raw_out_.size()) {
        const std::size_t remaining = raw_out_.size() - raw_out_offset_;
        iovec part{
            .iov_base = raw_out_.data() + raw_out_offset_,
            .iov_len = remaining,
        };
        msghdr msg{};
        msg.msg_iov = &part;
        msg.msg_iovlen = 1;

        const ssize_t sent = ::sendmsg(fd_.get(), &msg, send_flags);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            fail_connection("socket write failed");
            return;
        }
        if (sent == 0) {
            fail_connection("socket write returned zero");
            return;
        }
        raw_out_offset_ += static_cast<std::size_t>(sent);
        if (raw_out_offset_ == raw_out_.size()) {
            raw_out_.clear();
            raw_out_offset_ = 0;
        }
    }

    while (!out_queue_.empty()) {
        OutgoingMessage& front = out_queue_.front();
        const std::size_t remaining = front.bytes.size() - front.sent;
        iovec part{
            .iov_base = front.bytes.data() + front.sent,
            .iov_len = remaining,
        };
        msghdr msg{};
        msg.msg_iov = &part;
        msg.msg_iovlen = 1;

        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * kMaxCmsgFds)> control{};
        std::vector<int> raw_fds;
        // Unix descriptors accompany the first byte of the message and are never resent on later
        // partial writes.
        if (front.sent == 0 && !front.fds.empty()) {
            if (front.fds.size() > kMaxKernelFds) {
                fail_connection("too many outgoing file descriptors");
                return;
            }
            raw_fds.reserve(front.fds.size());
            for (const UniqueFd& fd : front.fds) {
                raw_fds.push_back(fd.get());
            }
            const std::size_t fd_bytes = sizeof(int) * raw_fds.size();
            msg.msg_control = control.data();
            msg.msg_controllen = static_cast<decltype(msg.msg_controllen)>(CMSG_SPACE(fd_bytes));
            cmsghdr* hdr = CMSG_FIRSTHDR(&msg);
            if (hdr == nullptr) {
                fail_connection("invalid control message buffer");
                return;
            }
            hdr->cmsg_level = SOL_SOCKET;
            hdr->cmsg_type = SCM_RIGHTS;
            hdr->cmsg_len = static_cast<decltype(hdr->cmsg_len)>(CMSG_LEN(fd_bytes));
            std::memcpy(CMSG_DATA(hdr), raw_fds.data(), fd_bytes);
        }

        const ssize_t sent = ::sendmsg(fd_.get(), &msg, send_flags);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            fail_connection("socket write failed");
            return;
        }
        if (sent == 0) {
            fail_connection("socket write returned zero");
            return;
        }
        if (front.sent == 0 && !front.fds.empty()) {
            // The kernel has queued the SCM_RIGHTS references; drop our duplicates right away.
            front.fds.clear();
        }
        front.sent += static_cast<std::size_t>(sent);
        if (front.sent == front.bytes.size()) {
            outgoing_bytes_ -= front.bytes.size();
            out_queue_.pop_front();
        }
    }
}

void Connection::reset_incoming_frame() noexcept {
    in_state_ = FrameState::prefix;
    in_prefix_len_ = 0;
    in_header_end_ = 0;
    in_expected_size_ = 0;
    in_skip_fields_remaining_ = 0;
    in_skip_bytes_remaining_ = 0;
    in_skip_fds_remaining_ = 0;
    in_skip_fds_known_ = false;
    in_header_scanner_.reset();
    if (in_msg_.capacity() > kMaxInitialReserveBytes) {
        std::vector<std::byte>{}.swap(in_msg_);
    } else {
        in_msg_.clear();
    }
}

std::size_t Connection::max_open_queued_fds() const noexcept {
    if (options_.limits.max_fds == 0) {
        return 0;
    }
    if (options_.limits.max_fds >= kMaxCmsgFds / 2) {
        return kMaxCmsgFds;
    }
    return options_.limits.max_fds * 2;
}

void Connection::queue_incoming_fds(std::vector<UniqueFd> fds, std::uint64_t batch_end) {
    if (fds.empty()) {
        return;
    }
    std::size_t index = 0;
    while (index < fds.size() && in_skip_fds_remaining_ > 0) {
        fds[index].reset();
        --in_skip_fds_remaining_;
        ++index;
    }
    const std::size_t remaining = fds.size() - index;
    if (remaining == 0) {
        return;
    }
    if (remaining > kMaxQueuedFdEntries || in_fds_.size() > kMaxQueuedFdEntries - remaining) {
        fds.clear();
        fail_connection("too many queued file descriptors");
        return;
    }
    const std::size_t max_open = max_open_queued_fds();
    const bool drop_batch = remaining > options_.limits.max_fds;
    for (; index < fds.size(); ++index) {
        if (!drop_batch && in_open_fds_ < max_open) {
            in_fds_.push_back(IncomingFd{.batch_end = batch_end, .fd = std::move(fds[index])});
            ++in_open_fds_;
        } else {
            fds[index].reset();
            in_fds_.push_back(IncomingFd{.batch_end = batch_end, .fd = {}});
        }
    }
}

void Connection::discard_incoming_fds(std::size_t count) noexcept {
    while (count > 0 && !in_fds_.empty()) {
        if (in_fds_.front().fd.valid()) {
            --in_open_fds_;
        }
        in_fds_.pop_front();
        --count;
    }
    in_skip_fds_remaining_ += count;
}

bool Connection::take_incoming_fds(std::size_t count, std::vector<UniqueFd>& out) {
    out.clear();
    out.reserve(count);
    bool all_valid = true;
    for (std::size_t i = 0; i < count; ++i) {
        UniqueFd fd = std::move(in_fds_.front().fd);
        in_fds_.pop_front();
        if (fd.valid()) {
            --in_open_fds_;
            out.push_back(std::move(fd));
        } else {
            all_valid = false;
        }
    }
    if (!all_valid) {
        out.clear();
    }
    return all_valid;
}

bool Connection::check_orphaned_fds() {
    if (!in_fds_.empty() && in_fds_.front().batch_end <= in_stream_consumed_) {
        fail_connection("more file descriptors than header unix_fds");
        return false;
    }
    return true;
}

void Connection::finish_skipped_message() {
    in_stream_consumed_ += in_expected_size_;
    const bool fds_known = in_skip_fds_known_;
    const std::size_t fds_missing = in_skip_fds_remaining_;
    reset_incoming_frame();

    if (!fds_known) {
        if (!in_fds_.empty()) {
            fail_connection("cannot match file descriptors to skipped message");
        }
        return;
    }
    if (fds_missing > 0) {
        fail_connection("fewer file descriptors than the header claims");
        return;
    }
    [[maybe_unused]] const bool ok = check_orphaned_fds();
}

void Connection::feed_messages(std::span<const std::byte> data, std::vector<UniqueFd> fds) {
    const std::shared_ptr<bool> alive = alive_;
    in_stream_received_ += data.size();
    queue_incoming_fds(std::move(fds), in_stream_received_);
    if (!*alive || state_ == State::lost) {
        return;
    }
    if ((in_state_ == FrameState::skip && !in_skip_fds_known_ && !in_fds_.empty()) ||
        (in_state_ == FrameState::skip_header && !in_header_scanner_ && !in_fds_.empty())) {
        fail_connection("cannot match file descriptors to skipped message");
        return;
    }

    while (!data.empty() && state_ != State::lost) {
        if (in_state_ == FrameState::prefix) {
            const std::size_t need = kHeaderPrefixBytes - in_prefix_len_;
            const std::size_t take = std::min(need, data.size());
            std::memcpy(in_prefix_.data() + in_prefix_len_, data.data(), take);
            in_prefix_len_ += take;
            data = data.subspan(take);

            if (in_prefix_len_ < kHeaderPrefixBytes) {
                return;
            }
            const std::expected<wire::FramePrefix, Error> frame = wire::frame_prefix(in_prefix_);
            if (!frame) {
                fail_connection(frame.error().reason);
                return;
            }
            in_header_end_ = frame->header_end;
            in_expected_size_ = frame->total_size;
            const bool oversize = frame->total_size > wire::max_message_bytes(options_.limits) ||
                                  frame->fields_length > wire::max_array_bytes(options_.limits);

            if (oversize) {
                in_skip_fds_remaining_ = 0;
                if (frame->fields_length == 0) {
                    in_state_ = FrameState::skip;
                    in_skip_bytes_remaining_ = frame->total_size - kHeaderPrefixBytes;
                    in_skip_fds_known_ = true;
                    if (in_skip_bytes_remaining_ == 0) {
                        finish_skipped_message();
                        if (!*alive || state_ == State::lost) {
                            return;
                        }
                    }
                    continue;
                }
                in_header_scanner_ = std::make_unique<wire::HeaderFdScanner>();
                in_header_scanner_->start(frame->order, frame->fields_length);
                in_state_ = FrameState::skip_header;
                in_skip_fields_remaining_ = frame->fields_length;
                in_skip_bytes_remaining_ =
                    frame->total_size - kHeaderPrefixBytes - frame->fields_length;
                in_skip_fds_known_ = false;
                continue;
            }

            in_msg_.clear();
            in_msg_.reserve(std::min(frame->total_size, kMaxInitialReserveBytes));
            in_msg_.insert(in_msg_.end(), in_prefix_.begin(), in_prefix_.end());
            in_state_ = FrameState::header;

            if (in_msg_.size() < in_header_end_) {
                continue;
            }
        }

        if (in_state_ == FrameState::skip_header) {
            const std::size_t take = std::min(in_skip_fields_remaining_, data.size());
            const std::span<const std::byte> piece = data.first(take);
            in_skip_fields_remaining_ -= take;
            data = data.subspan(take);

            if (in_header_scanner_ && !in_header_scanner_->failed()) {
                if (!in_header_scanner_->feed(piece)) {
                    in_header_scanner_.reset();
                    if (!in_fds_.empty()) {
                        fail_connection("cannot match file descriptors to skipped message");
                        return;
                    }
                }
            }

            if (in_skip_fields_remaining_ == 0) {
                if (in_header_scanner_ && in_header_scanner_->done() &&
                    !in_header_scanner_->failed()) {
                    const std::uint32_t fd_count = in_header_scanner_->unix_fds();
                    in_header_scanner_.reset();
                    in_skip_fds_known_ = true;
                    if (fd_count > 0 && !auth_.unix_fds_agreed()) {
                        fail_connection("unix file descriptors without negotiation");
                        return;
                    }
                    discard_incoming_fds(fd_count);
                } else {
                    in_header_scanner_.reset();
                    in_skip_fds_known_ = false;
                    if (!in_fds_.empty()) {
                        fail_connection("cannot match file descriptors to skipped message");
                        return;
                    }
                }
                in_state_ = FrameState::skip;
                if (in_skip_bytes_remaining_ == 0) {
                    finish_skipped_message();
                    if (!*alive || state_ == State::lost) {
                        return;
                    }
                }
            }
            continue;
        }

        if (in_state_ == FrameState::header) {
            if (in_msg_.size() < in_header_end_) {
                const std::size_t need = in_header_end_ - in_msg_.size();
                const std::size_t take = std::min(need, data.size());
                in_msg_.insert(in_msg_.end(), data.begin(),
                               data.begin() + static_cast<std::ptrdiff_t>(take));
                data = data.subspan(take);
                if (in_msg_.size() < in_header_end_) {
                    return;
                }
            }

            const std::size_t body_remaining = in_expected_size_ - in_header_end_;
            if (body_remaining == 0) {
                std::vector<std::byte> complete = std::move(in_msg_);
                reset_incoming_frame();
                handle_complete_message(std::move(complete));
                if (!*alive || state_ == State::lost) {
                    return;
                }
                continue;
            }

            if (in_fds_.size() > options_.limits.max_fds) {
                const std::expected<std::uint32_t, Error> fd_count = wire::header_unix_fds(in_msg_);
                if (fd_count && *fd_count > options_.limits.max_fds) {
                    std::vector<std::byte>{}.swap(in_msg_);
                    in_state_ = FrameState::skip;
                    in_skip_bytes_remaining_ = body_remaining;
                    in_skip_fds_known_ = true;
                    if (!auth_.unix_fds_agreed()) {
                        fail_connection("unix file descriptors without negotiation");
                        return;
                    }
                    discard_incoming_fds(*fd_count);
                    continue;
                }
            }

            in_state_ = FrameState::body;
            continue;
        }

        if (in_state_ == FrameState::body) {
            const std::size_t need = in_expected_size_ - in_msg_.size();
            const std::size_t take = std::min(need, data.size());
            in_msg_.insert(in_msg_.end(), data.begin(),
                           data.begin() + static_cast<std::ptrdiff_t>(take));
            data = data.subspan(take);

            if (in_msg_.size() == in_expected_size_) {
                std::vector<std::byte> complete = std::move(in_msg_);
                reset_incoming_frame();
                handle_complete_message(std::move(complete));
                if (!*alive || state_ == State::lost) {
                    return;
                }
            }
            continue;
        }

        const std::size_t take = std::min(in_skip_bytes_remaining_, data.size());
        in_skip_bytes_remaining_ -= take;
        data = data.subspan(take);

        if (in_skip_bytes_remaining_ == 0) {
            finish_skipped_message();
            if (!*alive || state_ == State::lost) {
                return;
            }
        }
    }
}

void Connection::handle_complete_message(std::vector<std::byte> raw) {
    in_stream_consumed_ += raw.size();

    ReceivedMessage message;
    message.bytes = std::move(raw);
    const std::expected<MessageView, Error> parsed =
        parse_message(message.bytes, in_fds_.size(), options_.limits);
    if (!parsed) {
        const std::expected<std::uint32_t, Error> fd_count = wire::header_unix_fds(message.bytes);
        if (!fd_count) {
            if (!in_fds_.empty()) {
                fail_connection("cannot match file descriptors to malformed message");
            }
            return;
        }
        if (*fd_count > 0 && !auth_.unix_fds_agreed()) {
            fail_connection("unix file descriptors without negotiation");
            return;
        }
        if (*fd_count > in_fds_.size()) {
            fail_connection("fewer file descriptors than the header claims");
            return;
        }
        discard_incoming_fds(*fd_count);
        [[maybe_unused]] const bool ok = check_orphaned_fds();
        return;
    }

    if (parsed->header.unix_fds > 0 && !auth_.unix_fds_agreed()) {
        fail_connection("unix file descriptors without negotiation");
        return;
    }

    std::vector<UniqueFd> msg_fds;
    const bool fds_intact = take_incoming_fds(parsed->header.unix_fds, msg_fds);
    if (!in_fds_.empty() && in_fds_.front().batch_end <= in_stream_consumed_) {
        msg_fds.clear();
        fail_connection("more file descriptors than header unix_fds");
        return;
    }
    if (!fds_intact) {
        return;
    }

    message.view = *parsed;
    message.fds = std::move(msg_fds);
    dispatch_message(std::move(message));
}

void Connection::dispatch_message(ReceivedMessage message) {
    if (state_ == State::hello) {
        if ((message.view.header.type == MessageType::method_return ||
             message.view.header.type == MessageType::error) &&
            message.view.header.reply_serial == kHelloSerial &&
            message.view.header.sender == kBusService) {
            handle_hello_reply(message);
            return;
        }
        if (message.view.header.type == MessageType::signal) {
            handle_signal(message);
        }
        return;
    }

    switch (message.view.header.type) {
        case MessageType::method_return:
        case MessageType::error:
            handle_reply(std::move(message));
            return;
        case MessageType::signal:
            handle_signal(message);
            return;
        case MessageType::method_call:
            handle_method_call(std::move(message));
            return;
    }
}

void Connection::handle_hello_reply(const ReceivedMessage& message) {
    const std::shared_ptr<bool> alive = alive_;
    if (message.view.header.type == MessageType::error) {
        fail_connection("Hello call rejected by bus");
        return;
    }
    Reader reader = message.reader(options_.limits);
    const std::expected<std::string_view, Error> name = reader.string();
    if (!name || !reader.finish() || !is_bus_name(*name) || !name->starts_with(':')) {
        fail_connection("invalid Hello reply");
        return;
    }
    unique_name_.assign(*name);
    state_ = State::ready;
    handshake_deadline_ = TimePoint::max();

    flush_deferred();
    if (!*alive || state_ == State::lost) {
        return;
    }
    flush_outgoing();
    if (!*alive || state_ == State::lost) {
        return;
    }
    if (ready_handler_) {
        ReadyCallback on_ready = std::move(ready_handler_);
        ready_handler_ = {};
        on_ready();
    }
}

void Connection::handle_reply(ReceivedMessage message) {
    const auto it = pending_calls_.find(message.view.header.reply_serial);
    if (it == pending_calls_.end()) {
        return;  // unknown or already cancelled/timed-out reply
    }
    if (!reply_sender_matches(it->second.destination, message.view.header.sender,
                              message.view.header.type, options_.send_hello)) {
        return;  // spoofed or foreign reply
    }

    CallCallback callback = std::move(it->second.callback);
    pending_calls_.erase(it);
    if (!callback) {
        return;
    }

    if (message.view.header.type == MessageType::error) {
        CallError error;
        error.kind = CallErrorKind::remote;
        error.name = std::string{message.view.header.error_name};
        error.message = extract_error_text(message, options_.limits);
        callback(std::unexpected(std::move(error)));
        return;
    }
    callback(std::move(message));
}

void Connection::handle_signal(const ReceivedMessage& message) {
    const std::shared_ptr<bool> alive = alive_;
    std::vector<SignalId> matching;
    matching.reserve(subscriptions_.size());
    for (const SignalSubscription& sub : subscriptions_) {
        if (matches_signal(sub.rule, message.view, options_.limits)) {
            matching.push_back(sub.id);
        }
    }
    for (const SignalId id : matching) {
        const auto it = std::ranges::find(subscriptions_, id, &SignalSubscription::id);
        if (it == subscriptions_.end()) {
            continue;
        }
        const SignalCallback callback = it->callback;
        if (callback) {
            callback(message);
            if (!*alive || state_ == State::lost) {
                return;
            }
        }
    }
}

void Connection::handle_method_call(ReceivedMessage message) {
    if (method_call_handler_) {
        const MethodCallCallback handler = method_call_handler_;
        handler(std::move(message));
        return;
    }
    if ((message.view.header.flags & kNoReplyExpected) != 0U || state_ != State::ready) {
        return;
    }
    Header reply{};
    reply.type = MessageType::error;
    reply.reply_serial = message.view.header.serial;
    reply.error_name = "org.freedesktop.DBus.Error.UnknownMethod";
    reply.destination = message.view.header.sender;
    [[maybe_unused]] const auto sent = send(reply);
}

void Connection::fail_connection(std::string_view reason) {
    if (state_ == State::lost) {
        return;
    }
    const std::shared_ptr<bool> alive = alive_;

    state_ = State::lost;
    last_error_ = Error{reason};
    handshake_deadline_ = TimePoint::max();
    fd_.reset();
    std::vector<std::byte>{}.swap(raw_out_);
    raw_out_offset_ = 0;
    out_queue_.clear();
    deferred_out_.clear();
    outgoing_bytes_ = 0;
    reset_incoming_frame();
    std::vector<std::byte>{}.swap(in_msg_);
    in_fds_.clear();
    in_open_fds_ = 0;

    const Error error = last_error_;
    std::vector<CallId> pending_ids;
    pending_ids.reserve(pending_calls_.size());
    for (const auto& [serial, entry] : pending_calls_) {
        pending_ids.push_back(serial);
    }

    for (const CallId id : pending_ids) {
        const auto it = pending_calls_.find(id);
        if (it == pending_calls_.end()) {
            continue;  // cancelled by an earlier callback during teardown
        }
        CallCallback callback = std::move(it->second.callback);
        pending_calls_.erase(it);
        if (callback) {
            callback(std::unexpected(CallError{
                .kind = CallErrorKind::disconnected,
                .name = {},
                .message = std::string{reason},
            }));
            if (!*alive) {
                return;
            }
        }
    }
    pending_calls_.clear();
    // Move lost_handler_ only after pending callbacks finish: a pending callback may destroy an
    // external watcher (like DbusLoop) that unregisters its lost handler in its destructor.
    LostCallback on_lost = std::move(lost_handler_);
    lost_handler_ = {};
    if (on_lost) {
        on_lost(error);
    }
}

void Connection::drop_unsent_call(CallId id) noexcept {
    // Partially written messages (sent > 0) must stay so wire framing stays intact.
    const auto drop_unsent = [this, id](std::deque<OutgoingMessage>& queue) {
        for (auto it = queue.begin(); it != queue.end();) {
            if (it->call_id == id && it->sent == 0) {
                outgoing_bytes_ -= it->bytes.size();
                it = queue.erase(it);
            } else {
                ++it;
            }
        }
    };
    drop_unsent(deferred_out_);
    drop_unsent(out_queue_);
}

Connection::CallId Connection::allocate_serial() {
    while (true) {
        const CallId serial = next_serial_++;
        if (serial == 0 || (options_.send_hello && serial == kHelloSerial)) {
            continue;
        }
        if (pending_calls_.contains(serial)) {
            continue;
        }
        return serial;
    }
}

std::size_t Connection::queued_message_count() const noexcept {
    return out_queue_.size() + deferred_out_.size();
}

std::expected<Connection::OutgoingMessage, Error> Connection::prepare_outgoing(const Header& header,
                                                                               const Writer& body,
                                                                               CallId call_id) {
    if (!body.fds().empty() && (state_ == State::ready || state_ == State::hello) &&
        !auth_.unix_fds_agreed()) {
        return std::unexpected(Error{"unix file descriptors were not negotiated"});
    }
    if (body.fds().size() > kMaxKernelFds) {
        return std::unexpected(Error{"too many file descriptors"});
    }
    std::expected<Message, Error> built = build_message(header, body, options_.limits);
    if (!built) {
        return std::unexpected(built.error());
    }

    OutgoingMessage item;
    item.bytes = std::move(built->bytes);
    item.call_id = call_id;
    item.fds.reserve(built->fds.size());
    for (const int fd : built->fds) {
        std::expected<UniqueFd, Error> dup = UniqueFd::duplicate(fd);
        if (!dup) {
            return std::unexpected(dup.error());
        }
        item.fds.push_back(std::move(*dup));
    }
    return item;
}

std::expected<void, Error> Connection::enqueue_message(OutgoingMessage item) {
    if (queued_message_count() >= options_.max_outgoing_messages) {
        return std::unexpected(Error{"outgoing message queue full"});
    }
    if (item.bytes.size() > options_.max_outgoing_bytes ||
        outgoing_bytes_ > options_.max_outgoing_bytes - item.bytes.size()) {
        return std::unexpected(Error{"outgoing byte queue full"});
    }
    outgoing_bytes_ += item.bytes.size();
    if (state_ == State::ready) {
        out_queue_.push_back(std::move(item));
    } else {
        deferred_out_.push_back(std::move(item));
    }
    return {};
}

}  // namespace nordend::platform::dbus
