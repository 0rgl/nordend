#include "nordend/platform/systemd_mounts.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <set>
#include <string_view>
#include <unistd.h>
#include <utility>

#include "nordend/core/log.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/match.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "reconnect_backoff.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kService = "org.freedesktop.systemd1";
constexpr std::string_view kManagerPath = "/org/freedesktop/systemd1";
constexpr std::string_view kManagerIface = "org.freedesktop.systemd1.Manager";
constexpr std::string_view kMountIface = "org.freedesktop.systemd1.Mount";
constexpr std::string_view kAutomountIface = "org.freedesktop.systemd1.Automount";
constexpr std::string_view kUnitIface = "org.freedesktop.systemd1.Unit";
constexpr std::string_view kPropertiesIface = "org.freedesktop.DBus.Properties";
constexpr std::string_view kAlreadySubscribed = "org.freedesktop.systemd1.AlreadySubscribed";
constexpr std::string_view kMountSuffix = ".mount";
constexpr std::string_view kAutomountSuffix = ".automount";

constexpr std::chrono::milliseconds kDefaultReadTimeout{std::chrono::seconds{2}};
// Signals arrive in bursts (daemon-reload, mount + automount): re-read once after they settle.
constexpr std::chrono::milliseconds kDefaultSettle{150};
// Bounded pipeline well below dbus::ConnectionOptions::max_pending_calls (256).
constexpr std::size_t kMaxInFlight = 32;

bool is_service_unavailable(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name.ends_with(".ServiceUnknown") || error.name.ends_with(".NameHasNoOwner"));
}

bool is_unit_gone(const dbus::CallError& error) {
    return error.kind == dbus::CallErrorKind::remote &&
           (error.name == "org.freedesktop.DBus.Error.UnknownObject" ||
            error.name == "org.freedesktop.DBus.Error.UnknownInterface" ||
            error.name == "org.freedesktop.systemd1.NoSuchUnit");
}

std::string error_text(const dbus::CallError& error) {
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

bool normalize_mount_point(std::string_view raw, std::filesystem::path& out) {
    if (raw.empty() || raw.front() != '/') {
        return false;
    }
    std::filesystem::path point = std::filesystem::path{raw}.lexically_normal();
    if (!point.has_filename()) {
        point = point.parent_path();
    }
    if (!point.is_absolute() || point == point.root_path()) {
        return false;
    }
    out = std::move(point);
    return true;
}

bool has_unit_suffix(std::string_view name, std::string_view suffix) {
    return name.size() > suffix.size() && name.ends_with(suffix);
}

bool is_mount_unit_signal(const dbus::ReceivedMessage& message) {
    if (message.header().signature != "so") {
        return false;
    }
    dbus::Reader reader = message.reader();
    const auto name = reader.string();
    if (!name) {
        return false;
    }
    if (!reader.object_path() || !reader.finish()) {
        return false;
    }
    return has_unit_suffix(*name, kMountSuffix) || has_unit_suffix(*name, kAutomountSuffix);
}

bool is_reload_finished_signal(const dbus::ReceivedMessage& message) {
    if (message.header().signature != "b") {
        return false;
    }
    dbus::Reader reader = message.reader();
    const auto reloading = reader.boolean();
    if (!reloading || !reader.finish()) {
        return false;
    }
    return !*reloading;
}

}  // namespace

std::expected<std::vector<SystemdUnitEntry>, dbus::Error> parse_systemd_units(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "a(ssssssouso)") {
        return std::unexpected(dbus::Error{"unexpected ListUnitsByPatterns signature"});
    }
    dbus::Reader reader = message.reader(limits);
    if (const auto entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }

    std::vector<SystemdUnitEntry> units;
    std::size_t count = 0;
    while (!reader.at_end()) {
        if (++count > kMaxSystemdUnits) {
            return std::unexpected(dbus::Error{"too many systemd units"});
        }
        if (const auto entry = reader.enter_struct(); !entry) {
            return std::unexpected(entry.error());
        }
        const auto name = reader.string();
        if (!name) {
            return std::unexpected(name.error());
        }
        // description, load_state, active_state, sub_state, following
        for (int field = 0; field < 5; ++field) {
            if (const auto ignored = reader.string(); !ignored) {
                return std::unexpected(ignored.error());
            }
        }
        const auto path = reader.object_path();
        if (!path) {
            return std::unexpected(path.error());
        }
        if (const auto job_id = reader.uint32(); !job_id) {
            return std::unexpected(job_id.error());
        }
        if (const auto job_type = reader.string(); !job_type) {
            return std::unexpected(job_type.error());
        }
        if (const auto job_path = reader.object_path(); !job_path) {
            return std::unexpected(job_path.error());
        }
        if (const auto left = reader.leave(); !left) {
            return std::unexpected(left.error());
        }
        if (has_unit_suffix(*name, kMountSuffix)) {
            units.push_back({.name = std::string{*name}, .path = std::string{*path}});
        }
    }

    if (const auto left = reader.leave(); !left) {
        return std::unexpected(left.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return units;
}

std::expected<SystemdMountProperties, dbus::Error> parse_systemd_mount_properties(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "a{sv}") {
        return std::unexpected(dbus::Error{"unexpected Mount properties signature"});
    }
    dbus::Reader reader = message.reader(limits);
    SystemdMountProperties props;
    const auto ok = dbus::read_properties(
        reader,
        [&props](std::string_view key,
                 dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            if (key == "Where") {
                const auto r = value.read_string(props.where);
                if (!r) {
                    return std::unexpected(r.error());
                }
                if (*r && props.where.size() > kMaxSystemdPathBytes) {
                    return std::unexpected(dbus::Error{"Where exceeds maximum length"});
                }
            } else if (key == "What") {
                const auto r = value.read_string(props.what);
                if (!r) {
                    return std::unexpected(r.error());
                }
                if (*r && props.what.size() > kMaxSystemdWhatBytes) {
                    return std::unexpected(dbus::Error{"What exceeds maximum length"});
                }
            } else if (key == "Type") {
                const auto r = value.read_string(props.type);
                if (!r) {
                    return std::unexpected(r.error());
                }
                if (*r && props.type.size() > kMaxSystemdTypeBytes) {
                    return std::unexpected(dbus::Error{"Type exceeds maximum length"});
                }
            } else if (key == "Options") {
                if (const auto r = value.read_string(props.options); !r) {
                    return std::unexpected(r.error());
                }
            }
            return {};
        });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    return props;
}

std::expected<std::string, dbus::Error> parse_systemd_fragment_path(
    const dbus::MessageView& message, const dbus::Limits& limits) {
    if (message.header.signature != "v") {
        return std::unexpected(dbus::Error{"unexpected FragmentPath signature"});
    }
    dbus::Reader reader = message.reader(limits);
    std::string path;
    bool is_string = false;
    const auto ok = dbus::read_variant(
        reader, [&](dbus::VariantReader& value) -> std::expected<void, dbus::Error> {
            const auto matched = value.read_string(path);
            if (!matched) {
                return std::unexpected(matched.error());
            }
            is_string = *matched;
            return {};
        });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    if (const auto finished = reader.finish(); !finished) {
        return std::unexpected(finished.error());
    }
    if (!is_string) {
        return std::unexpected(dbus::Error{"FragmentPath is not a string"});
    }
    if (path.size() > kMaxSystemdPathBytes) {
        return std::unexpected(dbus::Error{"FragmentPath exceeds maximum length"});
    }
    if (!path.empty() && path.front() != '/') {
        return std::unexpected(dbus::Error{"relative FragmentPath"});
    }
    return path;
}

bool is_systemd_unit_fragment(std::string_view path) {
    if (path.empty() || path.size() > kMaxSystemdPathBytes || path.front() != '/') {
        return false;
    }
    const std::size_t last_slash = path.rfind('/');
    const std::string_view filename = path.substr(last_slash + 1);
    if (!has_unit_suffix(filename, kMountSuffix) && !has_unit_suffix(filename, kAutomountSuffix)) {
        return false;
    }
    static constexpr std::array<std::string_view, 5> kUnitRoots{
        "/etc/systemd/", "/run/systemd/",           "/usr/lib/systemd/",
        "/lib/systemd/", "/usr/local/lib/systemd/",
    };
    const bool under_root = std::ranges::any_of(
        kUnitRoots, [path](std::string_view prefix) { return path.starts_with(prefix); });
    if (!under_root) {
        return false;
    }
    std::string_view rest = path;
    while (!rest.empty()) {
        const std::size_t slash = rest.find('/');
        const std::string_view part = rest.substr(0, slash);
        if (part == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(slash + 1);
    }
    return true;
}

bool systemd_mount_from(const SystemdMountProperties& props, fs::FstabMount& out) {
    std::filesystem::path point;
    if (!normalize_mount_point(props.where, point)) {
        return false;
    }
    if (!fs::is_network_fs_type(props.type)) {
        return false;
    }
    out.source = props.what.empty() ? props.type : props.what;
    out.point = std::move(point);
    out.type = props.type;
    return true;
}

struct SystemdMounts::Impl {
    struct KnownMount {
        fs::FstabMount mount;
        std::string fragment_path;
    };

    struct FragmentQuery {
        std::string unit_path;
        fs::FstabMount mount;
    };

    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
    core::EventLoop& loop;
    Changed changed;
    FragmentExists fragment_exists;
    std::chrono::milliseconds read_timeout;
    std::chrono::milliseconds settle_delay;
    dbus::Address bus_address;
    ReconnectBackoff backoff;
    std::unique_ptr<dbus::Connection> connection;
    std::unique_ptr<DbusLoop> bus;
    bool unavailable_logged{false};
    bool service_unavailable{false};
    bool ever_connected{false};
    bool connection_ready{false};
    bool subscribed{false};
    bool subscribe_failed{false};

    core::EventLoop::SourceId settle{0};
    bool refresh_active{false};
    bool dirty{false};
    std::uint64_t refresh_gen{0};
    dbus::Connection::TimePoint refresh_deadline;
    std::set<dbus::Connection::CallId> active_calls;
    std::deque<std::string> pending_units;
    std::deque<FragmentQuery> pending_fragments;
    std::size_t in_flight{0};
    std::set<std::filesystem::path> inspected_points;
    std::vector<KnownMount> round_results;

    std::vector<KnownMount> known;
    std::vector<fs::FstabMount> mounts;

    Impl(core::EventLoop& event_loop, Changed on_change, std::chrono::milliseconds timeout,
         std::chrono::milliseconds settle_ms, FragmentExists exists_fn,
         std::chrono::milliseconds reconnect_initial, std::chrono::milliseconds reconnect_max)
        : loop{event_loop},
          changed{std::move(on_change)},
          fragment_exists{std::move(exists_fn)},
          read_timeout{timeout},
          settle_delay{settle_ms},
          backoff{"systemd-mounts", reconnect_initial, reconnect_max} {}

    ~Impl() {
        *alive = false;
        loop.remove(settle);
        backoff.cancel(loop);
        bus.reset();
        connection.reset();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] bool available() const noexcept {
        return !service_unavailable && connection != nullptr && !connection->lost() &&
               bus != nullptr && !bus->lost();
    }

    void sync() const {
        if (bus) {
            bus->sync();
        }
    }

    void log_unavailable(std::string_view reason) {
        if (unavailable_logged) {
            return;
        }
        unavailable_logged = true;
        log::info(
            "systemd-mounts: no system bus or systemd ({}); only /etc/fstab mounts are checked",
            reason);
    }

    [[nodiscard]] std::chrono::milliseconds remaining_timeout() const {
        const auto now = dbus::Connection::Clock::now();
        if (now >= refresh_deadline) {
            return std::chrono::milliseconds{0};
        }
        return std::max(std::chrono::milliseconds{1},
                        std::chrono::ceil<std::chrono::milliseconds>(refresh_deadline - now));
    }

    void on_connect_failed(std::string_view reason) {
        if (!ever_connected || service_unavailable) {
            service_unavailable = true;
            log_unavailable(reason);
            return;
        }
        backoff.note_attempt_failed(reason);
        retry();
    }

    void on_bus_lost() {
        const std::string reason = connection ? std::string{connection->last_error().reason}
                                              : std::string{"connection lost"};
        loop.remove(settle);
        settle = 0;
        abort_refresh({});
        if (service_unavailable) {
            return;
        }
        if (!ever_connected) {
            service_unavailable = true;
            log_unavailable(reason);
            return;
        }
        backoff.note_lost(reason);
        retry();
    }

    void retry() {
        if (!ever_connected || service_unavailable || bus_address.target.empty()) {
            return;
        }
        backoff.schedule(loop, alive, [this] {
            bus.reset();
            connection.reset();
            connect();
        });
    }

    void connect() {
        dbus::ConnectionOptions options;
        options.negotiate_unix_fd = false;
        options.handshake_timeout = read_timeout;
        options.default_call_timeout = read_timeout;
        auto conn = dbus::Connection::connect(bus_address, options);
        if (!conn) {
            on_connect_failed(conn.error().reason);
            return;
        }
        connection = std::move(*conn);

        if (const auto matched = add_signal_matches(); !matched) {
            connection.reset();
            on_connect_failed(matched.error().reason);
            return;
        }

        connection_ready = false;
        subscribed = false;
        subscribe_failed = false;
        bus = std::make_unique<DbusLoop>(loop, *connection, "systemd-mounts", /*log_loss=*/false);
        bus->set_lost_handler([this, guard = alive] {
            if (*guard) {
                on_bus_lost();
            }
        });
        start_refresh();
    }

    void note_systemd_ready() {
        ever_connected = true;
        if (!connection_ready) {
            connection_ready = true;
            backoff.note_ready();
        }
    }

    std::expected<void, dbus::Error> add_signal_matches() {
        struct RuleSpec {
            std::string_view path;
            std::string_view interface;
            std::string_view member;
            std::string_view arg0;
            bool has_arg0;
        };

        static constexpr std::array<RuleSpec, 5> kSpecs{{
            {.path = kManagerPath,
             .interface = kManagerIface,
             .member = "UnitNew",
             .arg0 = {},
             .has_arg0 = false},
            {.path = kManagerPath,
             .interface = kManagerIface,
             .member = "UnitRemoved",
             .arg0 = {},
             .has_arg0 = false},
            {.path = kManagerPath,
             .interface = kManagerIface,
             .member = "Reloading",
             .arg0 = {},
             .has_arg0 = false},
            {.path = {},
             .interface = kPropertiesIface,
             .member = "PropertiesChanged",
             .arg0 = kMountIface,
             .has_arg0 = true},
            {.path = {},
             .interface = kPropertiesIface,
             .member = "PropertiesChanged",
             .arg0 = kAutomountIface,
             .has_arg0 = true},
        }};

        for (const RuleSpec& spec : kSpecs) {
            dbus::MatchRule rule;
            rule.sender = std::string{kService};
            rule.path = std::string{spec.path};
            rule.interface = std::string{spec.interface};
            rule.member = std::string{spec.member};
            rule.arg0 = std::string{spec.arg0};
            rule.has_arg0 = spec.has_arg0;

            const auto sub = connection->add_match(
                std::move(rule), [this, guard = alive](const dbus::ReceivedMessage& message) {
                    if (!*guard) {
                        return;
                    }
                    on_signal(message);
                });
            if (!sub) {
                return std::unexpected(sub.error());
            }
        }
        return {};
    }

    void on_signal(const dbus::ReceivedMessage& message) {
        const std::string_view member = message.header().member;
        if ((member == "UnitNew" || member == "UnitRemoved") && !is_mount_unit_signal(message)) {
            return;
        }
        if (member == "Reloading" && !is_reload_finished_signal(message)) {
            return;
        }
        refresh_soon();
    }

    void refresh_soon() {
        if (!available()) {
            return;
        }
        if (settle != 0) {
            return;
        }
        settle = loop.add_timer(settle_delay, std::chrono::milliseconds{0}, [this, guard = alive] {
            if (!*guard) {
                return;
            }
            settle = 0;
            start_refresh();
        });
    }

    void handle_service_unavailable(std::string_view reason) {
        const std::string reason_copy{reason};
        refresh_active = false;
        dirty = false;
        ++refresh_gen;
        active_calls.clear();
        pending_units.clear();
        pending_fragments.clear();
        inspected_points.clear();
        round_results.clear();
        in_flight = 0;
        loop.remove(settle);
        settle = 0;
        // Release the socket while systemd is not present on this bus.
        bus.reset();
        connection.reset();
        if (!ever_connected) {
            service_unavailable = true;
            backoff.cancel(loop);
            log_unavailable(reason_copy);
            return;
        }
        // Systemd was previously seen on this bus; treat absence after reconnect as transient.
        backoff.note_lost(reason_copy);
        retry();
    }

    void abort_refresh(std::string_view reason, bool keep_dirty = false) {
        if (!reason.empty()) {
            log::warn("systemd-mounts: {}", reason);
        }
        const bool retry = keep_dirty && dirty;
        ++refresh_gen;
        if (connection) {
            for (const dbus::Connection::CallId id : active_calls) {
                connection->cancel_call(id);
            }
        }
        active_calls.clear();
        pending_units.clear();
        pending_fragments.clear();
        inspected_points.clear();
        round_results.clear();
        in_flight = 0;
        refresh_active = false;
        dirty = false;
        sync();
        if (retry && available()) {
            refresh_soon();
        }
    }

    void start_refresh() {
        if (!available()) {
            return;
        }
        if (refresh_active) {
            dirty = true;
            return;
        }
        refresh_active = true;
        dirty = false;
        ++refresh_gen;
        refresh_deadline = dbus::Connection::Clock::now() + read_timeout;
        active_calls.clear();
        pending_units.clear();
        pending_fragments.clear();
        inspected_points.clear();
        round_results.clear();
        in_flight = 0;

        if (!subscribed && !subscribe_failed) {
            call_subscribe();
            return;
        }
        call_list_units();
    }

    void call_subscribe() {
        const std::chrono::milliseconds timeout = remaining_timeout();
        if (timeout.count() <= 0) {
            abort_refresh("read deadline exceeded");
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = kManagerPath,
            .interface = kManagerIface,
            .member = "Subscribe",
            .flags = dbus::kNoAutoStart,
            .timeout = timeout,
        };
        const std::uint64_t gen = refresh_gen;
        const auto id_holder = std::make_shared<dbus::Connection::CallId>(0);
        const auto sent = connection->call(
            params, [this, guard = alive, gen,
                     id_holder](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard || gen != refresh_gen) {
                    return;
                }
                active_calls.erase(*id_holder);
                if (!reply) {
                    if (reply.error().kind == dbus::CallErrorKind::remote &&
                        reply.error().name == kAlreadySubscribed) {
                        subscribed = true;
                        note_systemd_ready();
                        call_list_units();
                        return;
                    }
                    if (is_service_unavailable(reply.error())) {
                        handle_service_unavailable(error_text(reply.error()));
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::disconnected) {
                        abort_refresh({});
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::timeout ||
                        reply.error().kind == dbus::CallErrorKind::protocol) {
                        abort_refresh(error_text(reply.error()));
                        return;
                    }
                    // Subscribe may be denied by policy or hit subscriber limits;
                    // ListUnitsByPatterns can still succeed for an initial snapshot without live
                    // signals.
                    if (!subscribe_failed) {
                        subscribe_failed = true;
                        log::warn(
                            "systemd-mounts: Subscribe failed ({}); continuing without live "
                            "signals",
                            error_text(reply.error()));
                    }
                    call_list_units();
                    return;
                }
                subscribed = true;
                note_systemd_ready();
                call_list_units();
            });
        if (!sent) {
            abort_refresh(sent.error().reason);
            return;
        }
        *id_holder = *sent;
        active_calls.insert(*sent);
        sync();
    }

    void call_list_units() {
        const std::chrono::milliseconds timeout = remaining_timeout();
        if (timeout.count() <= 0) {
            abort_refresh("read deadline exceeded");
            return;
        }
        dbus::Writer body;
        if (!body.open_array("s") || !body.close() || !body.open_array("s") ||
            !body.string("*.mount") || !body.close()) {
            abort_refresh("failed to encode ListUnitsByPatterns");
            return;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = kManagerPath,
            .interface = kManagerIface,
            .member = "ListUnitsByPatterns",
            .flags = dbus::kNoAutoStart,
            .timeout = timeout,
        };
        const std::uint64_t gen = refresh_gen;
        const auto id_holder = std::make_shared<dbus::Connection::CallId>(0);
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, gen,
             id_holder](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!*guard || gen != refresh_gen) {
                    return;
                }
                active_calls.erase(*id_holder);
                if (!reply) {
                    if (is_service_unavailable(reply.error())) {
                        handle_service_unavailable(error_text(reply.error()));
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::disconnected) {
                        abort_refresh({});
                        return;
                    }
                    const bool keep_dirty = reply.error().kind == dbus::CallErrorKind::remote;
                    abort_refresh(error_text(reply.error()), keep_dirty);
                    return;
                }
                note_systemd_ready();
                const auto units = parse_systemd_units(reply->view);
                if (!units) {
                    abort_refresh("malformed ListUnitsByPatterns reply (" +
                                      std::string{units.error().reason} + ")",
                                  true);
                    return;
                }
                std::set<std::string> seen_paths;
                for (const SystemdUnitEntry& unit : *units) {
                    if (seen_paths.insert(unit.path).second) {
                        pending_units.push_back(unit.path);
                    }
                }
                pump_queries();
            });
        if (!sent) {
            abort_refresh(sent.error().reason);
            return;
        }
        *id_holder = *sent;
        active_calls.insert(*sent);
        sync();
    }

    void pump_queries() {
        while (in_flight < kMaxInFlight && (!pending_fragments.empty() || !pending_units.empty())) {
            const std::chrono::milliseconds timeout = remaining_timeout();
            if (timeout.count() <= 0) {
                abort_refresh("read deadline exceeded");
                return;
            }
            if (!pending_fragments.empty()) {
                FragmentQuery query = std::move(pending_fragments.front());
                pending_fragments.pop_front();
                if (!send_fragment_query(std::move(query), timeout)) {
                    return;
                }
            } else {
                std::string unit_path = std::move(pending_units.front());
                pending_units.pop_front();
                if (!send_mount_properties_query(std::move(unit_path), timeout)) {
                    return;
                }
            }
        }
        sync();
        if (pending_units.empty() && pending_fragments.empty() && in_flight == 0) {
            finalize_refresh();
        }
    }

    bool send_mount_properties_query(std::string unit_path, std::chrono::milliseconds timeout) {
        dbus::Writer body;
        if (!body.string(kMountIface)) {
            abort_refresh("failed to encode Properties.GetAll");
            return false;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = unit_path,
            .interface = kPropertiesIface,
            .member = "GetAll",
            .flags = dbus::kNoAutoStart,
            .timeout = timeout,
        };
        const std::uint64_t gen = refresh_gen;
        const auto id_holder = std::make_shared<dbus::Connection::CallId>(0);
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, gen, id_holder, path = std::move(unit_path)](
                std::expected<dbus::ReceivedMessage, dbus::CallError> reply) mutable {
                if (!*guard || gen != refresh_gen) {
                    return;
                }
                active_calls.erase(*id_holder);
                --in_flight;
                if (!reply) {
                    if (is_service_unavailable(reply.error())) {
                        handle_service_unavailable(error_text(reply.error()));
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::disconnected) {
                        abort_refresh({});
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::timeout) {
                        abort_refresh(error_text(reply.error()));
                        return;
                    }
                    if (!is_unit_gone(reply.error())) {
                        log::debug("systemd-mounts: {} properties failed: {}", path,
                                   error_text(reply.error()));
                    }
                    pump_queries();
                    return;
                }
                const auto props = parse_systemd_mount_properties(reply->view);
                if (!props) {
                    abort_refresh("malformed Mount properties reply (" +
                                      std::string{props.error().reason} + ")",
                                  true);
                    return;
                }
                std::filesystem::path normalized;
                if (normalize_mount_point(props->where, normalized)) {
                    inspected_points.insert(std::move(normalized));
                }
                fs::FstabMount mount;
                if (systemd_mount_from(*props, mount)) {
                    pending_fragments.push_back(
                        {.unit_path = std::move(path), .mount = std::move(mount)});
                }
                pump_queries();
            });
        if (!sent) {
            abort_refresh(sent.error().reason);
            return false;
        }
        *id_holder = *sent;
        active_calls.insert(*sent);
        ++in_flight;
        return true;
    }

    bool send_fragment_query(FragmentQuery query, std::chrono::milliseconds timeout) {
        dbus::Writer body;
        if (!body.string(kUnitIface) || !body.string("FragmentPath")) {
            abort_refresh("failed to encode Properties.Get");
            return false;
        }
        const dbus::CallParams params{
            .destination = kService,
            .path = query.unit_path,
            .interface = kPropertiesIface,
            .member = "Get",
            .flags = dbus::kNoAutoStart,
            .timeout = timeout,
        };
        const std::uint64_t gen = refresh_gen;
        const auto id_holder = std::make_shared<dbus::Connection::CallId>(0);
        const auto sent = connection->call(
            params, body,
            [this, guard = alive, gen, id_holder, mount = std::move(query.mount)](
                std::expected<dbus::ReceivedMessage, dbus::CallError> reply) mutable {
                if (!*guard || gen != refresh_gen) {
                    return;
                }
                active_calls.erase(*id_holder);
                --in_flight;
                if (!reply) {
                    if (is_service_unavailable(reply.error())) {
                        handle_service_unavailable(error_text(reply.error()));
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::disconnected) {
                        abort_refresh({});
                        return;
                    }
                    if (reply.error().kind == dbus::CallErrorKind::timeout) {
                        abort_refresh(error_text(reply.error()));
                        return;
                    }
                    // Keep the network mount even if FragmentPath could not be fetched.
                    round_results.push_back({.mount = std::move(mount), .fragment_path = {}});
                    pump_queries();
                    return;
                }
                auto fragment = parse_systemd_fragment_path(reply->view);
                if (!fragment) {
                    log::warn("systemd-mounts: malformed FragmentPath reply ({})",
                              fragment.error().reason);
                    round_results.push_back({.mount = std::move(mount), .fragment_path = {}});
                    pump_queries();
                    return;
                }
                round_results.push_back(
                    {.mount = std::move(mount), .fragment_path = std::move(*fragment)});
                pump_queries();
            });
        if (!sent) {
            abort_refresh(sent.error().reason);
            return false;
        }
        *id_holder = *sent;
        active_calls.insert(*sent);
        ++in_flight;
        return true;
    }

    [[nodiscard]] bool unit_file_exists(const std::string& path) const {
        if (!is_systemd_unit_fragment(path)) {
            return false;
        }
        if (fragment_exists) {
            return fragment_exists(path);
        }
        return ::access(path.c_str(), F_OK) == 0;
    }

    void finalize_refresh() {
        // Retain previously discovered units that systemd garbage-collected while inactive (e.g.
        // after unmount) as long as their unit file still exists in a systemd unit directory.
        std::vector<KnownMount> merged;
        merged.reserve(round_results.size() + known.size());
        std::set<std::filesystem::path> seen_points;
        for (KnownMount& item : round_results) {
            if (seen_points.insert(item.mount.point).second) {
                merged.push_back(std::move(item));
            }
        }
        for (const KnownMount& prev : known) {
            if (!inspected_points.contains(prev.mount.point) &&
                unit_file_exists(prev.fragment_path) &&
                seen_points.insert(prev.mount.point).second) {
                merged.push_back(prev);
            }
        }
        std::ranges::sort(merged, {}, [](const KnownMount& item) { return item.mount.point; });

        std::vector<fs::FstabMount> fresh;
        fresh.reserve(merged.size());
        for (const KnownMount& item : merged) {
            fresh.push_back(item.mount);
        }

        known = std::move(merged);
        round_results.clear();
        inspected_points.clear();
        refresh_active = false;

        if (fresh != mounts) {
            mounts = std::move(fresh);
            if (changed) {
                const Changed on_change = changed;
                const std::vector<fs::FstabMount> snapshot = mounts;
                const std::shared_ptr<bool> guard = alive;
                on_change(snapshot);
                if (!*guard) {
                    return;
                }
            }
        }
        if (dirty && available()) {
            dirty = false;
            start_refresh();
        }
    }
};

SystemdMounts::SystemdMounts(core::EventLoop& loop, Changed changed)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), kDefaultReadTimeout, kDefaultSettle,
                                   FragmentExists{}, kDefaultReconnectInitial,
                                   kDefaultReconnectMax)} {
    const std::expected<dbus::Address, dbus::Error> address = dbus::system_bus_address();
    if (!address) {
        impl_->service_unavailable = true;
        impl_->log_unavailable(address.error().reason);
        return;
    }
    impl_->bus_address = *address;
    impl_->connect();
}

SystemdMounts::SystemdMounts(core::EventLoop& loop, Changed changed,
                             const dbus::Address& bus_address,
                             std::chrono::milliseconds read_timeout,
                             std::chrono::milliseconds settle, FragmentExists fragment_exists,
                             std::chrono::milliseconds reconnect_initial,
                             std::chrono::milliseconds reconnect_max)
    : impl_{std::make_unique<Impl>(loop, std::move(changed), read_timeout, settle,
                                   std::move(fragment_exists), reconnect_initial, reconnect_max)} {
    impl_->bus_address = bus_address;
    impl_->connect();
}

SystemdMounts::~SystemdMounts() = default;

bool SystemdMounts::available() const noexcept { return impl_->available(); }

bool SystemdMounts::busy() const noexcept { return impl_->refresh_active; }

const std::vector<fs::FstabMount>& SystemdMounts::mounts() const noexcept { return impl_->mounts; }

}  // namespace nordend::platform
