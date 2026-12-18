#include "nordend/portal/file_manager.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/file.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/launcher.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): unistd.h hides it in C++

namespace nordend::portal {
namespace {

namespace dbus = platform::dbus;

constexpr std::string_view kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";
constexpr std::string_view kErrorLimitsExceeded = "org.freedesktop.DBus.Error.LimitsExceeded";

struct ArgvUsage {
    std::size_t bytes{0};
    bool oversized{false};
};

std::size_t add_saturated(std::size_t a, std::size_t b) noexcept {
    if (b > std::numeric_limits<std::size_t>::max() - a) {
        return std::numeric_limits<std::size_t>::max();
    }
    return a + b;
}

void account_entry(ArgvUsage& usage, std::string_view entry) noexcept {
    if (entry.size() >= kMaxSingleArgBytes) {
        usage.oversized = true;
    }
    const std::size_t item = add_saturated(entry.size(), 1 + sizeof(char*));
    usage.bytes = add_saturated(usage.bytes, item);
}

ArgvUsage measure_list(const std::vector<std::string>& list) noexcept {
    ArgvUsage usage{.bytes = sizeof(char*), .oversized = false};  // terminating nullptr
    for (const std::string& entry : list) {
        account_entry(usage, entry);
    }
    return usage;
}

// Measures argv together with the child environment platform::Launcher will build (current environ
// with extra_env's keys replaced, plus extra_env) without copying environ strings.
ArgvUsage measure_spawn(const std::vector<std::string>& argv,
                        const std::vector<std::string>& extra_env) noexcept {
    ArgvUsage usage = measure_list(argv);
    usage.bytes = add_saturated(usage.bytes, sizeof(char*));  // envp terminating nullptr
    const auto name_of = [](std::string_view variable) noexcept {
        return variable.substr(0, variable.find('='));
    };
    for (char** variable = environ; variable != nullptr && *variable != nullptr; ++variable) {
        const std::string_view own{*variable};
        const bool replaced =
            !extra_env.empty() &&
            std::ranges::any_of(extra_env,
                                [&, own_name = name_of(own)](const std::string& added) noexcept {
                                    return name_of(added) == own_name;
                                });
        if (!replaced) {
            account_entry(usage, own);
        }
    }
    for (const std::string& added : extra_env) {
        account_entry(usage, added);
    }
    return usage;
}

}  // namespace

std::expected<ParsedShowCall, dbus::Error> parse_show_call(const dbus::MessageView& message,
                                                           const dbus::Limits& limits) {
    if (message.header.signature != "ass") {
        return std::unexpected(dbus::Error{"unexpected FileManager1 call signature"});
    }
    dbus::Reader reader = message.reader(limits);
    if (const auto ok = reader.enter_array(); !ok) {
        return std::unexpected(ok.error());
    }
    ParsedShowCall parsed;
    while (!reader.at_end()) {
        if (parsed.uris.size() >= kMaxShowUris) {
            return std::unexpected(dbus::Error{"too many URIs"});
        }
        const auto uri = reader.string();
        if (!uri) {
            return std::unexpected(uri.error());
        }
        if (uri->size() > kMaxUriBytes) {
            return std::unexpected(dbus::Error{"URI too long"});
        }
        parsed.uris.emplace_back(*uri);
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }
    const auto startup_id = reader.string();
    if (!startup_id) {
        return std::unexpected(startup_id.error());
    }
    if (startup_id->size() > kMaxStartupIdBytes) {
        return std::unexpected(dbus::Error{"startup_id too long"});
    }
    if (startup_id->find_first_of("\r\n") != std::string_view::npos) {
        return std::unexpected(dbus::Error{"invalid startup_id"});
    }
    if (const auto ok = reader.finish(); !ok) {
        return std::unexpected(ok.error());
    }
    parsed.startup_id.assign(*startup_id);
    return parsed;
}

std::vector<std::string> show_arguments(Show show, const std::vector<std::string>& uris) {
    std::vector<std::string> paths;
    paths.reserve(uris.size());
    for (const std::string& uri : uris) {
        if (const std::optional<std::filesystem::path> path = core::path_from_uri(uri)) {
            paths.push_back(path->string());
        }
    }
    if (paths.empty()) {
        return {};
    }
    std::vector<std::string> arguments;
    arguments.reserve(paths.size() + 2);
    switch (show) {
        case Show::folders:
            break;
        case Show::items:
            arguments.emplace_back("--reveal");
            break;
        case Show::properties:
            arguments.emplace_back("--properties");
            break;
    }
    arguments.emplace_back("--");  // a path that starts with "-" is still a path
    arguments.insert(arguments.end(), paths.begin(), paths.end());
    return arguments;
}

std::size_t argv_budget() noexcept {
    const long arg_max = ::sysconf(_SC_ARG_MAX);
    if (std::cmp_less(arg_max, kFallbackArgvBudget)) {
        return kFallbackArgvBudget / 2;
    }
    return static_cast<std::size_t>(arg_max) / 2;
}

std::size_t argv_bytes(const std::vector<std::string>& argv,
                       const std::vector<std::string>& env) noexcept {
    return add_saturated(measure_list(argv).bytes, measure_list(env).bytes);
}

bool argv_fits(const std::vector<std::string>& argv, const std::vector<std::string>& env,
               std::size_t budget) noexcept {
    const ArgvUsage args_usage = measure_list(argv);
    const ArgvUsage env_usage = measure_list(env);
    if (args_usage.oversized || env_usage.oversized) {
        return false;
    }
    return add_saturated(args_usage.bytes, env_usage.bytes) <= budget;
}

struct FileManager::Impl {
    Impl(core::EventLoop& event_loop, dbus::ObjectServer& object_server,
         std::filesystem::path nordend)
        : loop{event_loop},
          server{object_server},
          program{std::move(nordend)},
          launcher{event_loop} {}

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    ~Impl() {
        *alive = false;
        if (idle_timer != 0) {
            loop.remove(idle_timer);
        }
        server.remove_interface(kFileManagerPath, kFileManagerInterface);
    }

    core::EventLoop& loop;
    dbus::ObjectServer& server;
    std::filesystem::path program;
    platform::Launcher launcher;
    std::size_t pending_launches{0};
    std::size_t started{0};
    std::chrono::milliseconds idle_after{0};
    std::function<void()> idle;
    core::EventLoop::SourceId idle_timer{0};
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

    // (Re)starts the idle countdown.
    void rest() {
        if (idle_timer != 0) {
            loop.remove(idle_timer);
            idle_timer = 0;
        }
        if (idle && idle_after.count() > 0) {
            idle_timer = loop.add_timer(idle_after, std::chrono::milliseconds{0}, [this] {
                idle_timer = 0;
                if (idle) {
                    const std::function<void()> on_idle = idle;
                    on_idle();
                }
            });
        }
    }

    // A call: nordend started with what it asks, the reply already on its way.
    void show(const char* method, std::vector<std::string> argv, std::vector<std::string> env) {
        rest();
        if (argv.empty()) {
            log::info("file manager: {} with no local file, nothing to show", method);
            return;
        }
        ++pending_launches;
        // After the method returns: the caller has its reply before anything is started.
        const std::shared_ptr<bool> guard = alive;
        loop.post([this, guard, argv = std::move(argv), env = std::move(env), method] {
            if (!*guard) {
                return;
            }
            if (pending_launches > 0) {
                --pending_launches;
            }
            const std::error_code error =
                launcher.spawn(argv, {}, env, [](const platform::Launcher::Exit& /*exit*/) {});
            if (error) {
                log::error("file manager: {}: cannot start {}: {}", method, program.string(),
                           error.message());
                return;
            }
            ++started;
            log::info("file manager: {} ({} argument(s))", method, argv.size() - 1);
        });
    }
};

FileManager::FileManager(core::EventLoop& loop, dbus::ObjectServer& server,
                         std::filesystem::path program)
    : impl_{std::make_unique<Impl>(loop, server, std::move(program))} {
    Impl& impl = *impl_;
    const auto make_method = [&impl](const char* name, Show what) {
        return dbus::MethodSpec{
            .name = name,
            .in_args =
                {
                    {.name = "uris", .signature = "as"},
                    {.name = "startup_id", .signature = "s"},
                },
            .out_args = {},
            .handler =
                [&impl, name, what](const dbus::ReceivedMessage& message, dbus::MethodReply reply) {
                    const auto parsed = parse_show_call(message.view);
                    if (!parsed) {
                        log::warn("file manager: {} rejected ({})", name, parsed.error().reason);
                        [[maybe_unused]] const auto sent =
                            reply.error(kErrorInvalidArgs, parsed.error().reason);
                        return;
                    }
                    std::vector<std::string> argv = show_arguments(what, parsed->uris);
                    if (argv.empty()) {
                        [[maybe_unused]] const auto sent = reply.reply();
                        impl.show(name, {}, {});
                        return;
                    }
                    const std::size_t active = impl.pending_launches + impl.launcher.running();
                    if (active >= kMaxPendingLaunches) {
                        log::warn("file manager: {} rejected (too many concurrent launches: {})",
                                  name, active);
                        [[maybe_unused]] const auto sent =
                            reply.error(kErrorLimitsExceeded, "too many concurrent launches");
                        return;
                    }
                    std::vector<std::string> full_argv;
                    full_argv.reserve(argv.size() + 1);
                    full_argv.push_back(impl.program.string());
                    for (std::string& arg : argv) {
                        full_argv.push_back(std::move(arg));
                    }
                    std::vector<std::string> extra_env;
                    if (!parsed->startup_id.empty()) {
                        extra_env.reserve(2);
                        extra_env.push_back("XDG_ACTIVATION_TOKEN=" + parsed->startup_id);
                        extra_env.push_back("DESKTOP_STARTUP_ID=" + parsed->startup_id);
                    }
                    const ArgvUsage usage = measure_spawn(full_argv, extra_env);
                    const std::size_t budget = argv_budget();
                    if (usage.oversized || usage.bytes > budget) {
                        log::warn(
                            "file manager: {} rejected (too many files: {} URI(s), {} bytes, "
                            "budget {})",
                            name, parsed->uris.size(), usage.bytes, budget);
                        [[maybe_unused]] const auto sent =
                            reply.error(kErrorLimitsExceeded, "too many files");
                        return;
                    }
                    [[maybe_unused]] const auto sent = reply.reply();
                    impl.show(name, std::move(full_argv), std::move(extra_env));
                },
        };
    };

    dbus::InterfaceSpec iface{
        .name = std::string{kFileManagerInterface},
        .methods =
            {
                make_method("ShowFolders", Show::folders),
                make_method("ShowItems", Show::items),
                make_method("ShowItemProperties", Show::properties),
            },
    };
    if (const auto added = server.add_interface(kFileManagerPath, std::move(iface)); !added) {
        log::error("file manager: cannot export {}: {}", kFileManagerInterface,
                   added.error().reason);
    }
}

FileManager::~FileManager() = default;

void FileManager::set_idle_handler(std::chrono::milliseconds after, std::function<void()> idle) {
    impl_->idle_after = after;
    impl_->idle = std::move(idle);
    impl_->rest();
}

std::size_t FileManager::started() const noexcept { return impl_->started; }

}  // namespace nordend::portal
