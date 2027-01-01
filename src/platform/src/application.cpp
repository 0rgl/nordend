#include "nordend/platform/application.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/core/file.hpp"
#include "nordend/core/log.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";

constexpr std::string_view kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";
constexpr std::string_view kErrorNotSupported = "org.freedesktop.DBus.Error.NotSupported";

bool is_valid_token(std::string_view token) noexcept {
    if (token.size() > kMaxActivationTokenBytes) {
        return false;
    }
    return std::ranges::all_of(token, [](char ch) noexcept {
        const auto uch = static_cast<unsigned char>(ch);
        return uch >= 0x20U && uch != 0x7FU;
    });
}

std::expected<std::string, dbus::Error> read_platform_data(dbus::Reader& reader) {
    std::size_t entries = 0;
    std::string activation_token;
    std::string startup_id;

    const auto ok = dbus::read_properties(
        reader,
        [&](std::string_view key, dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (entries >= kMaxPlatformDataEntries) {
                return std::unexpected(dbus::Error{"too many platform_data entries"});
            }
            ++entries;
            if (key == "activation-token") {
                std::string text;
                const auto matched = value.read_string(text);
                if (!matched) {
                    return std::unexpected(matched.error());
                }
                if (*matched) {
                    if (!is_valid_token(text)) {
                        return std::unexpected(dbus::Error{"invalid activation-token"});
                    }
                    activation_token = std::move(text);
                }
            } else if (key == "desktop-startup-id") {
                std::string text;
                const auto matched = value.read_string(text);
                if (!matched) {
                    return std::unexpected(matched.error());
                }
                if (*matched) {
                    if (!is_valid_token(text)) {
                        return std::unexpected(dbus::Error{"invalid desktop-startup-id"});
                    }
                    startup_id = std::move(text);
                }
            }
            return {};
        });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return activation_token.empty() ? std::move(startup_id) : std::move(activation_token);
}

std::expected<void, dbus::Error> write_platform_data(dbus::Writer& writer,
                                                     std::string_view activation_token) {
    if (const auto ok = writer.open_array("{sv}"); !ok) {
        return std::unexpected(ok.error());
    }
    if (!activation_token.empty() && is_valid_token(activation_token)) {
        // Check UTF-8 validity before opening the entry so a bad env var never aborts the call.
        dbus::Writer probe;
        if (probe.string(activation_token)) {
            if (const auto ok = writer.open_dict_entry(); !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = writer.string("activation-token"); !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = writer.open_variant("s"); !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = writer.string(activation_token); !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = writer.close(); !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = writer.close(); !ok) {
                return std::unexpected(ok.error());
            }
        }
    }
    return writer.close();
}

bool is_no_owner_error(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name.ends_with(".NameHasNoOwner") || error.name.ends_with(".ServiceUnknown"));
}

std::string call_error_text(const dbus::CallError& error) {
    if (!error.message.empty()) {
        return error.message;
    }
    if (!error.name.empty()) {
        return error.name;
    }
    if (error.kind == dbus::CallErrorKind::timeout) {
        return "call timed out";
    }
    if (error.kind == dbus::CallErrorKind::disconnected) {
        return "connection lost";
    }
    return "D-Bus error";
}

bool signal_matches_name(const dbus::ReceivedMessage& message, std::string_view expected) {
    if (message.header().signature != "s") {
        return false;
    }
    dbus::Reader reader = message.reader();
    const auto name = reader.string();
    return name && reader.finish() && *name == expected;
}

}  // namespace

std::expected<std::filesystem::path, dbus::Error> parse_open_uri(std::string_view uri) {
    if (uri.empty()) {
        return std::unexpected(dbus::Error{"empty URI"});
    }
    if (uri.size() > kMaxApplicationUriBytes) {
        return std::unexpected(dbus::Error{"URI too long"});
    }
    if (fs::is_trash_uri(uri)) {
        return fs::trash_path();
    }
    const std::optional<std::filesystem::path> path = core::path_from_uri(uri);
    if (!path || !path->is_absolute()) {
        return std::unexpected(
            dbus::Error{"URI must be a local absolute file:// path or trash:///"});
    }
    return *path;
}

std::expected<ParsedActivateCall, dbus::Error> parse_activate_call(const dbus::MessageView& message,
                                                                   const dbus::Limits& limits) {
    if (message.header.signature != "a{sv}") {
        return std::unexpected(dbus::Error{"unexpected Activate signature"});
    }
    dbus::Reader reader = message.reader(limits);
    auto token = read_platform_data(reader);
    if (!token) {
        return std::unexpected(token.error());
    }
    if (const auto ok = reader.finish(); !ok) {
        return std::unexpected(ok.error());
    }
    return ParsedActivateCall{.activation_token = std::move(*token)};
}

std::expected<ParsedOpenCall, dbus::Error> parse_open_call(const dbus::MessageView& message,
                                                           const dbus::Limits& limits) {
    if (message.header.signature != "asa{sv}") {
        return std::unexpected(dbus::Error{"unexpected Open signature"});
    }
    dbus::Reader reader = message.reader(limits);
    if (const auto ok = reader.enter_array(); !ok) {
        return std::unexpected(ok.error());
    }

    ParsedOpenCall parsed;
    while (!reader.at_end()) {
        if (parsed.paths.size() >= kMaxOpenUris) {
            return std::unexpected(dbus::Error{"too many URIs"});
        }
        const auto uri = reader.string();
        if (!uri) {
            return std::unexpected(uri.error());
        }
        auto path = parse_open_uri(*uri);
        if (!path) {
            return std::unexpected(path.error());
        }
        parsed.paths.push_back(std::move(*path));
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }

    auto token = read_platform_data(reader);
    if (!token) {
        return std::unexpected(token.error());
    }
    if (const auto ok = reader.finish(); !ok) {
        return std::unexpected(ok.error());
    }
    parsed.activation_token = std::move(*token);
    return parsed;
}

ActivateResult activate_existing(std::span<const std::filesystem::path> paths,
                                 std::string_view activation_token,
                                 std::chrono::milliseconds timeout) {
    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        return {.status = ActivateStatus::not_running,
                .reason = std::string{address.error().reason}};
    }
    return activate_existing(*address, paths, activation_token, timeout, kApplicationBusName);
}

ActivateResult activate_existing(const dbus::Address& bus_address,
                                 std::span<const std::filesystem::path> paths,
                                 std::string_view activation_token,
                                 std::chrono::milliseconds timeout, std::string_view bus_name) {
    if (!dbus::is_bus_name(bus_name) || bus_name.starts_with(':')) {
        return {.status = ActivateStatus::failed, .reason = "invalid bus name"};
    }
    if (timeout.count() <= 0) {
        return {.status = ActivateStatus::failed, .reason = "non-positive timeout"};
    }
    if (paths.size() > kMaxOpenUris) {
        return {.status = ActivateStatus::failed, .reason = "too many paths"};
    }

    dbus::Writer body;
    const std::string_view member = paths.empty() ? "Activate" : "Open";
    if (!paths.empty()) {
        if (const auto ok = body.open_array("s"); !ok) {
            return {.status = ActivateStatus::failed, .reason = std::string{ok.error().reason}};
        }
        for (const std::filesystem::path& path : paths) {
            std::string uri;
            if (fs::is_trash(path)) {
                uri = fs::trash_path().string();
            } else {
                if (!path.is_absolute()) {
                    return {.status = ActivateStatus::failed, .reason = "path must be absolute"};
                }
                uri = core::file_uri(path);
            }
            if (uri.size() > kMaxApplicationUriBytes) {
                return {.status = ActivateStatus::failed, .reason = "URI too long"};
            }
            if (const auto ok = body.string(uri); !ok) {
                return {.status = ActivateStatus::failed, .reason = std::string{ok.error().reason}};
            }
        }
        if (const auto ok = body.close(); !ok) {
            return {.status = ActivateStatus::failed, .reason = std::string{ok.error().reason}};
        }
    }
    if (const auto ok = write_platform_data(body, activation_token); !ok) {
        return {.status = ActivateStatus::failed, .reason = std::string{ok.error().reason}};
    }
    if (const auto ok = body.finish(); !ok) {
        return {.status = ActivateStatus::failed, .reason = std::string{ok.error().reason}};
    }

    const dbus::Connection::TimePoint deadline = dbus::Connection::Clock::now() + timeout;
    dbus::ConnectionOptions options;
    options.handshake_timeout = timeout;
    options.default_call_timeout = timeout;
    options.negotiate_unix_fd = false;

    std::expected<std::unique_ptr<dbus::Connection>, dbus::Error> connection =
        dbus::Connection::connect(bus_address, options);
    if (!connection) {
        return {.status = ActivateStatus::not_running,
                .reason = std::string{connection.error().reason}};
    }

    bool done = false;
    ActivateResult result{.status = ActivateStatus::failed, .reason = "timed out"};
    const dbus::CallParams params{
        .destination = bus_name,
        .path = kApplicationPath,
        .interface = kApplicationInterface,
        .member = member,
        .flags = dbus::kNoAutoStart,
        .timeout = timeout,
    };
    const auto sent =
        (*connection)
            ->call(params, body, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                done = true;
                if (reply) {
                    result = {.status = ActivateStatus::activated, .reason = {}};
                    return;
                }
                const dbus::CallError& err = reply.error();
                result.status =
                    is_no_owner_error(err) ? ActivateStatus::not_running : ActivateStatus::failed;
                result.reason = call_error_text(err);
            });
    if (!sent) {
        return {.status = ActivateStatus::failed, .reason = std::string{sent.error().reason}};
    }

    if (!dbus::run_until(**connection, [&] { return done; }, deadline)) {
        if ((*connection)->lost() && !(*connection)->last_error().reason.empty()) {
            return {.status = ActivateStatus::failed,
                    .reason = std::string{(*connection)->last_error().reason}};
        }
        return {.status = ActivateStatus::failed, .reason = "timed out"};
    }
    return result;
}

struct ApplicationService::Impl {
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    ApplicationHandlers handlers;
    std::string bus_name;
    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<DbusLoop> bus;
    std::unique_ptr<dbus::ObjectServer> server;
    bool owns_name{false};
    bool queued{false};

    Impl(ApplicationHandlers callbacks, std::string name)
        : handlers{std::move(callbacks)}, bus_name{std::move(name)} {}

    ~Impl() {
        *alive = false;
        server.reset();
        if (bus) {
            bus->set_lost_handler({});
            bus.reset();
        }
        if (connection) {
            connection->set_lost_handler({});
            connection->close();
            connection.reset();
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    void set_owned(bool value) {
        queued = false;
        if (owns_name == value) {
            return;
        }
        owns_name = value;
        log::info("application: {} bus name {}", value ? "acquired" : "lost", bus_name);
        if (handlers.on_name_changed) {
            const std::function<void(bool)> notify = handlers.on_name_changed;
            notify(value);
        }
    }

    void handle_activate(const dbus::ReceivedMessage& message, dbus::MethodReply reply) const {
        const std::shared_ptr<bool> guard = alive;
        const auto parsed = parse_activate_call(message.view);
        if (!parsed) {
            log::warn("application: Activate rejected ({})", parsed.error().reason);
            [[maybe_unused]] const auto sent =
                reply.error(kErrorInvalidArgs, parsed.error().reason);
            return;
        }
        [[maybe_unused]] const auto sent = reply.reply();
        if (!*guard || !handlers.on_activate) {
            return;
        }
        const auto callback = handlers.on_activate;
        callback(parsed->activation_token);
    }

    void handle_open(const dbus::ReceivedMessage& message, dbus::MethodReply reply) const {
        const std::shared_ptr<bool> guard = alive;
        const auto parsed = parse_open_call(message.view);
        if (!parsed) {
            log::warn("application: Open rejected ({})", parsed.error().reason);
            [[maybe_unused]] const auto sent =
                reply.error(kErrorInvalidArgs, parsed.error().reason);
            return;
        }
        [[maybe_unused]] const auto sent = reply.reply();
        if (!*guard || !handlers.on_open) {
            return;
        }
        const auto callback = handlers.on_open;
        callback(parsed->paths, parsed->activation_token);
    }

    static void handle_activate_action(const dbus::ReceivedMessage& /*message*/,
                                       dbus::MethodReply reply) {
        [[maybe_unused]] const auto sent =
            reply.error(kErrorNotSupported, "actions are not supported");
    }

    void start(core::EventLoop& loop, const dbus::Address& address) {
        if (!dbus::is_bus_name(bus_name) || bus_name.starts_with(':')) {
            log::error("application: invalid bus name {}", bus_name);
            return;
        }

        dbus::ConnectionOptions options;
        options.negotiate_unix_fd = false;
        std::expected<std::unique_ptr<dbus::Connection>, dbus::Error> conn =
            dbus::Connection::connect(address, options);
        if (!conn) {
            log::info("application: no session bus ({}); running without bus name",
                      conn.error().reason);
            return;
        }
        connection = std::move(*conn);

        // Export /io/github/_0rgl/Nordend before RequestName so the object is ready the moment
        // the bus grants the name (including after waiting in the queue).
        server = std::make_unique<dbus::ObjectServer>(*connection, [this, guard = alive] {
            if (*guard && bus) {
                bus->sync();
            }
        });
        dbus::InterfaceSpec iface{
            .name = std::string{kApplicationInterface},
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "Activate",
                        .in_args = {{.name = "platform_data", .signature = "a{sv}"}},
                        .out_args = {},
                        .handler =
                            [this, guard = alive](const dbus::ReceivedMessage& message,
                                                  dbus::MethodReply reply) {
                                if (!*guard) {
                                    return;
                                }
                                handle_activate(message, std::move(reply));
                            },
                    },
                    dbus::MethodSpec{
                        .name = "Open",
                        .in_args =
                            {
                                {.name = "uris", .signature = "as"},
                                {.name = "platform_data", .signature = "a{sv}"},
                            },
                        .out_args = {},
                        .handler =
                            [this, guard = alive](const dbus::ReceivedMessage& message,
                                                  dbus::MethodReply reply) {
                                if (!*guard) {
                                    return;
                                }
                                handle_open(message, std::move(reply));
                            },
                    },
                    dbus::MethodSpec{
                        .name = "ActivateAction",
                        .in_args =
                            {
                                {.name = "action_name", .signature = "s"},
                                {.name = "parameter", .signature = "av"},
                                {.name = "platform_data", .signature = "a{sv}"},
                            },
                        .out_args = {},
                        .handler = &Impl::handle_activate_action,
                    },
                },
        };
        if (const auto added = server->add_interface(kApplicationPath, std::move(iface)); !added) {
            log::error("application: cannot export {}: {}", kApplicationInterface,
                       added.error().reason);
            server.reset();
            connection.reset();
            return;
        }

        // Subscribe to NameAcquired and NameLost before RequestName so queued windows observe
        // ownership transitions without a race.
        const auto watch_signal = [&](std::string_view member, bool acquired) -> bool {
            dbus::MatchRule rule;
            rule.sender = std::string{kBusService};
            rule.path = std::string{kBusPath};
            rule.interface = std::string{kBusService};
            rule.member = std::string{member};
            rule.arg0 = bus_name;
            rule.has_arg0 = true;
            const auto sub = connection->add_match(
                std::move(rule),
                [this, guard = alive, acquired](const dbus::ReceivedMessage& message) {
                    if (!*guard || !signal_matches_name(message, bus_name)) {
                        return;
                    }
                    set_owned(acquired);
                });
            if (!sub) {
                log::warn("application: cannot watch {} ({})", member, sub.error().reason);
                return false;
            }
            return true;
        };
        if (!watch_signal("NameAcquired", true) || !watch_signal("NameLost", false)) {
            server.reset();
            connection.reset();
            return;
        }

        // RequestName with flags = 0 (no DO_NOT_QUEUE): the first window takes the name at once,
        // later windows queue behind it and take over when the owner closes.
        dbus::Writer req_body;
        if (!req_body.string(bus_name) || !req_body.uint32(0)) {
            server.reset();
            connection.reset();
            return;
        }
        const dbus::CallParams req_params{
            .destination = kBusService,
            .path = kBusPath,
            .interface = kBusService,
            .member = "RequestName",
        };
        const auto requested = connection->call(
            req_params, req_body,
            [this, guard = alive](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard) {
                    return;
                }
                if (!reply) {
                    log::warn("application: RequestName {} failed ({})", bus_name,
                              call_error_text(reply.error()));
                    return;
                }
                if (reply->header().signature != "u") {
                    log::warn("application: unexpected RequestName reply signature");
                    return;
                }
                dbus::Reader reader = reply->reader();
                const auto code = reader.uint32();
                if (!code || !reader.finish()) {
                    log::warn("application: malformed RequestName reply");
                    return;
                }
                const auto status = static_cast<dbus::RequestNameReply>(*code);
                if (dbus::is_name_acquired(status)) {
                    set_owned(true);
                } else if (status == dbus::RequestNameReply::in_queue) {
                    queued = !owns_name;
                    log::info("application: queued for bus name {}", bus_name);
                } else {
                    log::info("application: bus name {} unavailable (reply {})", bus_name, *code);
                }
            });
        if (!requested) {
            log::warn("application: RequestName {} could not be queued ({})", bus_name,
                      requested.error().reason);
            server.reset();
            connection.reset();
            return;
        }

        bus = std::make_unique<DbusLoop>(loop, *connection, "application");
        bus->set_lost_handler([this, guard = alive] {
            if (!*guard) {
                return;
            }
            queued = false;
            set_owned(false);
        });
    }
};

ApplicationService::ApplicationService(core::EventLoop& loop, ApplicationHandlers handlers)
    : impl_{std::make_unique<Impl>(std::move(handlers), std::string{kApplicationBusName})} {
    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        log::info("application: no session bus ({}); running without bus name",
                  address.error().reason);
        return;
    }
    impl_->start(loop, *address);
}

ApplicationService::ApplicationService(core::EventLoop& loop, ApplicationHandlers handlers,
                                       const dbus::Address& bus_address, std::string_view bus_name)
    : impl_{std::make_unique<Impl>(std::move(handlers), std::string{bus_name})} {
    impl_->start(loop, bus_address);
}

ApplicationService::~ApplicationService() = default;

bool ApplicationService::available() const noexcept {
    return impl_->connection && !impl_->connection->lost() && impl_->bus && !impl_->bus->lost();
}

bool ApplicationService::owns_name() const noexcept { return impl_->owns_name; }

bool ApplicationService::queued() const noexcept { return impl_->queued; }

}  // namespace nordend::platform
