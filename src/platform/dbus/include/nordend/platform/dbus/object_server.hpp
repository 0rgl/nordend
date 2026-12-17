#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform::dbus {

// Standard D-Bus RequestName flags and replies (D-Bus Specification: Message Bus Messages).
inline constexpr std::uint32_t kRequestNameAllowReplacement = 0x1U;
inline constexpr std::uint32_t kRequestNameReplaceExisting = 0x2U;
inline constexpr std::uint32_t kRequestNameDoNotQueue = 0x4U;

enum class RequestNameReply : std::uint8_t {
    primary_owner = 1,
    in_queue = 2,
    exists = 3,
    already_owner = 4,
};

[[nodiscard]] constexpr bool is_name_acquired(RequestNameReply reply) noexcept {
    return reply == RequestNameReply::primary_owner || reply == RequestNameReply::already_owner;
}

// Synchronously calls org.freedesktop.DBus.RequestName on `connection` using run_until().
// Only for service startup and tests; never call from an event loop.
[[nodiscard]] std::expected<RequestNameReply, Error> request_name(Connection& connection,
                                                                  std::string_view name,
                                                                  std::uint32_t flags,
                                                                  Connection::TimePoint deadline);

namespace detail {

struct ReplyTarget {
    std::function<std::expected<std::uint32_t, Error>(const Header&, const Writer*)> send;
    Limits limits{};
    bool alive{true};
};

}  // namespace detail

// Single-shot, move-only reply handle handed to an exported method handler. May be kept past the
// handler's return for deferred replies (such as a FileChooser picker). Respects
// NO_REPLY_EXPECTED, sends at most one reply, and emits org.freedesktop.DBus.Error.Failed if
// destroyed unanswered while its ObjectServer is still alive.
class MethodReply {
public:
    MethodReply() = default;
    ~MethodReply();

    MethodReply(const MethodReply&) = delete;
    MethodReply& operator=(const MethodReply&) = delete;
    MethodReply(MethodReply&& other) noexcept;
    MethodReply& operator=(MethodReply&& other) noexcept;

    [[nodiscard]] bool answered() const noexcept { return answered_; }

    [[nodiscard]] bool expects_reply() const noexcept { return !no_reply_expected_; }

    [[nodiscard]] std::expected<void, Error> reply();
    [[nodiscard]] std::expected<void, Error> reply(const Writer& body);
    [[nodiscard]] std::expected<void, Error> error(std::string_view error_name,
                                                   std::string_view message = {});

private:
    friend class ObjectServer;

    MethodReply(std::weak_ptr<detail::ReplyTarget> target, std::uint32_t serial,
                std::string destination, bool no_reply_expected) noexcept;

    void abandon() noexcept;

    std::weak_ptr<detail::ReplyTarget> target_;
    std::uint32_t serial_{0};
    std::string destination_;
    bool no_reply_expected_{false};
    bool answered_{true};
};

struct ArgSpec {
    std::string name;
    std::string signature;
};

using MethodHandler = std::function<void(const ReceivedMessage&, MethodReply)>;

struct MethodSpec {
    std::string name;
    std::vector<ArgSpec> in_args;
    std::vector<ArgSpec> out_args;
    MethodHandler handler;
};

struct InterfaceSpec {
    std::string name;
    std::vector<MethodSpec> methods;
};

// Exports D-Bus objects over a Connection (or a custom SendFn for unit tests and fuzzers).
// Handles dispatch, signature and body validation, deferred replies, NO_REPLY_EXPECTED,
// org.freedesktop.DBus.Introspectable.Introspect, and org.freedesktop.DBus.Peer.
// Must not outlive the Connection it attaches to.
class ObjectServer {
public:
    using SendFn = std::function<std::expected<std::uint32_t, Error>(const Header&, const Writer*)>;

    explicit ObjectServer(Connection& connection, std::function<void()> on_send = {},
                          const Limits& limits = {});
    explicit ObjectServer(SendFn send_fn, const Limits& limits = {});
    ~ObjectServer();

    ObjectServer(const ObjectServer&) = delete;
    ObjectServer& operator=(const ObjectServer&) = delete;
    ObjectServer(ObjectServer&&) = delete;
    ObjectServer& operator=(ObjectServer&&) = delete;

    [[nodiscard]] std::expected<void, Error> add_interface(std::string_view path,
                                                           InterfaceSpec interface);
    bool remove_interface(std::string_view path, std::string_view interface);
    bool remove_object(std::string_view path);

    void dispatch(const ReceivedMessage& message);

    // Overrides the machine ID reported by org.freedesktop.DBus.Peer.GetMachineId (for tests).
    void set_machine_id(std::string id) {
        machine_id_ = std::move(id);
        machine_id_loaded_ = true;
    }

    [[nodiscard]] std::string introspect_xml(std::string_view path) const;

    [[nodiscard]] static std::string escape_xml(std::string_view text);

    [[nodiscard]] static std::expected<std::string, Error> read_machine_id();

private:
    struct RegisteredMethod {
        std::string name;
        std::vector<ArgSpec> in_args;
        std::vector<ArgSpec> out_args;
        std::string in_signature;
        MethodHandler handler;
    };

    struct RegisteredInterface {
        std::string name;
        std::vector<RegisteredMethod> methods;
    };

    struct Object {
        std::vector<RegisteredInterface> interfaces;
    };

    [[nodiscard]] bool path_exists_or_is_ancestor(std::string_view path) const;
    [[nodiscard]] std::vector<std::string> child_nodes(std::string_view path) const;
    void handle_peer(const ReceivedMessage& message, MethodReply reply);
    void handle_introspectable(const ReceivedMessage& message, MethodReply reply) const;

    Connection* connection_{nullptr};
    Limits limits_;
    std::shared_ptr<detail::ReplyTarget> target_;
    std::map<std::string, Object, std::less<>> objects_;
    std::string machine_id_;
    bool machine_id_loaded_{false};
};

}  // namespace nordend::platform::dbus
