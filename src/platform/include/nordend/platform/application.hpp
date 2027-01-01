#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"

namespace nordend::platform {

inline constexpr std::string_view kApplicationBusName = "io.github._0rgl.Nordend";
inline constexpr std::string_view kApplicationPath = "/io/github/_0rgl/Nordend";
inline constexpr std::string_view kApplicationInterface = "org.freedesktop.Application";

// Total deadline for `--activate` / `[window] activate_existing`, including connecting, SASL
// authentication, Hello, and waiting for the running window's reply.
inline constexpr std::chrono::milliseconds kActivateTimeout{1000};

// Bounds for untrusted org.freedesktop.Application callers on the session bus.
inline constexpr std::size_t kMaxOpenUris = 32;
inline constexpr std::size_t kMaxApplicationUriBytes = 4096;
inline constexpr std::size_t kMaxActivationTokenBytes = 1024;
inline constexpr std::size_t kMaxPlatformDataEntries = 64;

struct ParsedActivateCall {
    std::string activation_token;
};

struct ParsedOpenCall {
    std::vector<std::filesystem::path> paths;
    std::string activation_token;
};

// Validates a single URI from org.freedesktop.Application.Open: only local `file://` URIs
// naming an absolute path or local `trash:` URIs within kMaxApplicationUriBytes and without NUL
// bytes.
[[nodiscard]] std::expected<std::filesystem::path, dbus::Error> parse_open_uri(
    std::string_view uri);

// Decodes org.freedesktop.Application.Activate (signature `a{sv}`) without throwing.
[[nodiscard]] std::expected<ParsedActivateCall, dbus::Error> parse_activate_call(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Decodes org.freedesktop.Application.Open (signature `asa{sv}`) without throwing.
[[nodiscard]] std::expected<ParsedOpenCall, dbus::Error> parse_open_call(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

enum class ActivateStatus : std::uint8_t {
    activated,    // a running instance accepted the call
    not_running,  // no session bus or no owner for the bus name
    failed,       // connection, protocol, remote error, or timeout
};

struct ActivateResult {
    ActivateStatus status{ActivateStatus::not_running};
    std::string reason;
};

// Hands off to a running Nordend instance via org.freedesktop.Application.Activate (when `paths`
// is empty) or Open (with `file://` URIs or `trash:///`). Uses kNoAutoStart so the bus never
// spawns a service. Never throws; falls back cleanly within `timeout`.
[[nodiscard]] ActivateResult activate_existing(
    std::span<const std::filesystem::path> paths, std::string_view activation_token,
    std::chrono::milliseconds timeout = kActivateTimeout);

[[nodiscard]] ActivateResult activate_existing(const dbus::Address& bus_address,
                                               std::span<const std::filesystem::path> paths,
                                               std::string_view activation_token,
                                               std::chrono::milliseconds timeout = kActivateTimeout,
                                               std::string_view bus_name = kApplicationBusName);

struct ApplicationHandlers {
    std::function<void(const std::string& activation_token)> on_activate;
    std::function<void(const std::vector<std::filesystem::path>& paths,
                       const std::string& activation_token)>
        on_open;
    std::function<void(bool owned)> on_name_changed;
};

// Exports org.freedesktop.Application at /io/github/_0rgl/Nordend and queues for the bus name
// without blocking the event loop. Subsequent windows wait in the RequestName queue and acquire
// the name automatically when the primary owner exits. Without a session bus, stays inactive and
// the window carries on normally.
//
// Loop thread only. Must not outlive the EventLoop.
class ApplicationService {
public:
    ApplicationService(core::EventLoop& loop, ApplicationHandlers handlers);
    ApplicationService(core::EventLoop& loop, ApplicationHandlers handlers,
                       const dbus::Address& bus_address,
                       std::string_view bus_name = kApplicationBusName);
    ~ApplicationService();

    ApplicationService(const ApplicationService&) = delete;
    ApplicationService& operator=(const ApplicationService&) = delete;
    ApplicationService(ApplicationService&&) = delete;
    ApplicationService& operator=(ApplicationService&&) = delete;

    [[nodiscard]] bool available() const noexcept;
    [[nodiscard]] bool owns_name() const noexcept;
    [[nodiscard]] bool queued() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nordend::platform
