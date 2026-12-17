// nordend-portal: Nordend as the desktop's file chooser (ROADMAP 4). Started by the session bus
// when xdg-desktop-portal first asks for org.freedesktop.impl.portal.desktop.nordend; one
// `nordend --pick` per request; gone after 30 seconds without one.
// With --file-manager1, org.freedesktop.FileManager1 instead (issue #16): "Show in Folder", one
// `nordend --reveal` per call, once `nordend --set-file-manager` has named it to the bus.
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <poll.h>
#include <string_view>
#include <sys/signalfd.h>
#include <unistd.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus_loop.hpp"
#include "nordend/portal/file_chooser.hpp"
#include "nordend/portal/file_manager.hpp"

namespace {

namespace core = nordend::core;
namespace dbus = nordend::platform::dbus;
namespace log = nordend::log;
namespace platform = nordend::platform;
namespace portal = nordend::portal;

constexpr std::chrono::milliseconds kIdle{30'000};
constexpr std::chrono::seconds kNameTimeout{10};

constexpr const char* kUsage =
    "usage: nordend-portal [--file-manager1] [--picker PROGRAM]\n"
    "  Nordend's file chooser for xdg-desktop-portal, started by the session bus.\n"
    "  --file-manager1   serve org.freedesktop.FileManager1 (\"Show in Folder\") instead\n"
    "  --picker PROGRAM  run PROGRAM instead of nordend\n";

int run(int argc, char** argv) {
    std::filesystem::path picker;
    bool file_manager = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--file-manager1") {
            file_manager = true;
        } else if (arg == "--picker" && i + 1 < argc) {
            picker = argv[++i];
        } else {
            std::fprintf(stderr, "nordend-portal: unknown option '%s'\n%s", argv[i], kUsage);
            return 2;
        }
    }
    if (picker.empty()) {
        picker = portal::default_picker();
    }
    log::init_from_env();

    // SIGINT and SIGTERM end the loop, so open pickers are closed on the way out.
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGPIPE);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    const dbus::UniqueFd signals{signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK)};
    if (!signals) {
        log::error("nordend-portal: signalfd failed");
        return 1;
    }

    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        log::error("nordend-portal: session bus unavailable ({})", address.error().reason);
        return 1;
    }
    std::expected<std::unique_ptr<dbus::Connection>, dbus::Error> connection =
        dbus::Connection::connect(*address);
    if (!connection) {
        log::error("nordend-portal: cannot connect to session bus ({})", connection.error().reason);
        return 1;
    }

    core::EventLoop loop;
    const int signals_fd = signals.get();
    loop.add_fd(signals_fd, POLLIN, [signals_fd, &loop](short /*revents*/) {
        signalfd_siginfo info{};
        if (read(signals_fd, &info, sizeof info) == sizeof info && info.ssi_signo != SIGPIPE) {
            log::info("portal: signal received, closing");
            loop.quit(0);
        }
    });
    platform::DbusLoop bus{loop, **connection, "portal"};
    bus.set_lost_handler([&loop] { loop.quit(0); });
    dbus::ObjectServer server{**connection, [&bus] { bus.sync(); }};

    const auto idle = [&loop] {
        log::info("portal: nothing asked for {} s, closing", kIdle.count() / 1000);
        loop.quit(0);
    };
    std::unique_ptr<portal::FileChooser> chooser;
    std::unique_ptr<portal::FileManager> manager;
    const std::string_view name = file_manager ? portal::kFileManagerName : portal::kBusName;
    if (file_manager) {
        manager = std::make_unique<portal::FileManager>(loop, server, picker);
        manager->set_idle_handler(kIdle, idle);
    } else {
        chooser = std::make_unique<portal::FileChooser>(loop, server, picker);
        chooser->set_idle_handler(kIdle, idle);
    }

    // The objects first, then the name: a caller started us for it and calls at once.
    int code = 0;
    const auto acquired = dbus::request_name(**connection, name, dbus::kRequestNameDoNotQueue,
                                             dbus::Connection::Clock::now() + kNameTimeout);
    if (!acquired) {
        log::error("nordend-portal: RequestName {} failed ({})", name, acquired.error().reason);
        code = 1;
    } else if (!dbus::is_name_acquired(*acquired)) {
        log::error("nordend-portal: bus name {} already owned (reply {})", name,
                   static_cast<std::uint32_t>(*acquired));
        code = 1;
    } else {
        log::info("portal: serving {} with {}", name, picker.string());
        bus.sync();
        code = loop.run();
    }

    // Drop the connection before tearing down pending pickers so unanswered replies stay quiet.
    (*connection)->set_lost_handler({});
    (*connection)->close();
    return code;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "nordend-portal: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "nordend-portal: unexpected error\n");
        return 1;
    }
}
