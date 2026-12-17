#include "nordend/platform/file_manager_config.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <system_error>

#include "nordend/core/file.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform {
namespace {

constexpr std::string_view kMarker = "# Written by nordend --set-file-manager";
constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr std::chrono::seconds kOwnerTimeout{5};

std::string read_whole(const std::filesystem::path& path) {
    std::ifstream in{path};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

std::string file_manager_service(const std::filesystem::path& portal) {
    std::string program = portal.string();
    if (program.find_first_of(" \t") != std::string::npos) {
        program = "\"" + program + "\"";
    }
    return std::format(
        "{}: \"Show in Folder\" opens Nordend.\n"
        "# `nordend --unset-file-manager` removes this file.\n"
        "[D-BUS Service]\n"
        "Name=org.freedesktop.FileManager1\n"
        "Exec={} --file-manager1\n",
        kMarker, program);
}

bool is_ours(std::string_view text) { return text.starts_with(kMarker); }

std::filesystem::path file_manager_service_path(const Environment& environment) {
    const std::filesystem::path home =
        environment.data_dirs.empty() ? std::filesystem::path{} : environment.data_dirs.front();
    return home / "dbus-1" / "services" / std::string{kFileManagerService};
}

std::optional<std::filesystem::path> portal_program() {
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return std::nullopt;
    }
    const std::filesystem::path folder = self.parent_path();
    const std::array<std::filesystem::path, 2> candidates{
        (folder / NORDEND_HELPERS_FROM_BIN / "nordend-portal").lexically_normal(),  // installed
        folder / "nordend-portal",  // the build tree
    };
    for (const std::filesystem::path& candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, error)) {
            return candidate;
        }
    }
    return std::nullopt;
}

ManagerChange set_file_manager(const Environment& environment, const std::filesystem::path& portal,
                               std::string_view owner, std::string_view folder_app) {
    const std::filesystem::path path = file_manager_service_path(environment);
    if (path.is_relative()) {
        return {.ok = false, .message = "no data folder to write the service file in\n"};
    }
    std::error_code error;
    if (std::filesystem::exists(path, error) && !is_ours(read_whole(path))) {
        return {.ok = false,
                .message = std::format("{} is another program's: left alone. Move it away first "
                                       "if Nordend should answer \"Show in Folder\".\n",
                                       path.string())};
    }
    if (const std::error_code failed =
            core::write_file_atomically(path, file_manager_service(portal))) {
        return {.ok = false,
                .message = std::format("cannot write {}: {}\n", path.string(), failed.message())};
    }
    std::string message =
        std::format("Wrote {}: \"Show in Folder\" now opens Nordend.\n", path.string());
    if (!owner.empty() && owner != "nordend-portal") {
        message += std::format(
            "{} holds org.freedesktop.FileManager1 right now: Nordend answers once it exits, or "
            "after you log out and in again.\n",
            owner);
    }
    if (folder_app != "nordend.desktop") {
        message += std::format(
            "Folders open with {}: `xdg-mime default nordend.desktop inode/directory` (or "
            "`nordend-setup configure`) opens them in Nordend too.\n",
            folder_app.empty() ? std::string_view{"no application"} : folder_app);
    }
    return {.ok = true, .message = std::move(message)};
}

ManagerChange unset_file_manager(const Environment& environment) {
    const std::filesystem::path path = file_manager_service_path(environment);
    std::error_code error;
    if (path.is_relative() || !std::filesystem::exists(path, error)) {
        return {.ok = true, .message = "Nordend was not set to answer \"Show in Folder\".\n"};
    }
    if (!is_ours(read_whole(path))) {
        return {.ok = true,
                .message = std::format("{} is another program's: left alone.\n", path.string())};
    }
    if (!std::filesystem::remove(path, error) || error) {
        return {.ok = false,
                .message = std::format("cannot remove {}: {}\n", path.string(), error.message())};
    }
    return {.ok = true,
            .message = std::format("Removed {}: \"Show in Folder\" goes back to the desktop's file "
                                   "manager once Nordend's service exits (30 s at most).\n",
                                   path.string())};
}

std::string bus_name_owner(std::string_view name) {
    const std::expected<dbus::Address, dbus::Error> address = dbus::session_bus_address();
    if (!address) {
        return {};
    }
    return bus_name_owner(name, *address);
}

std::string bus_name_owner(std::string_view name, const dbus::Address& bus_address) {
    if (name.empty()) {
        return {};
    }
    const dbus::Connection::TimePoint deadline = dbus::Connection::Clock::now() + kOwnerTimeout;
    dbus::ConnectionOptions options;
    options.handshake_timeout = kOwnerTimeout;
    options.default_call_timeout = kOwnerTimeout;

    std::expected<std::unique_ptr<dbus::Connection>, dbus::Error> bus =
        dbus::Connection::connect(bus_address, options);
    if (!bus) {
        return {};
    }

    dbus::Writer name_body;
    if (!name_body.string(name)) {
        return {};
    }

    bool has_owner_done = false;
    bool has_owner_ok = false;
    bool has_owner = false;
    const dbus::CallParams has_owner_params{
        .destination = kBusService,
        .path = kBusPath,
        .interface = kBusService,
        .member = "NameHasOwner",
        .timeout = kOwnerTimeout,
    };
    if (!(*bus)->call(has_owner_params, name_body,
                      [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                          has_owner_done = true;
                          if (!reply || reply->header().signature != "b") {
                              return;
                          }
                          dbus::Reader reader = reply->reader();
                          const auto value = reader.boolean();
                          if (!value || !reader.finish()) {
                              return;
                          }
                          has_owner = *value;
                          has_owner_ok = true;
                      })) {
        return {};
    }
    if (!dbus::run_until(
            **bus, [&] { return has_owner_done; }, deadline) ||
        !has_owner_ok || !has_owner) {
        return {};
    }

    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - dbus::Connection::Clock::now());
    if (remaining.count() <= 0) {
        return {};
    }

    bool pid_done = false;
    bool pid_ok = false;
    std::uint32_t pid = 0;
    const dbus::CallParams pid_params{
        .destination = kBusService,
        .path = kBusPath,
        .interface = kBusService,
        .member = "GetConnectionUnixProcessID",
        .timeout = remaining,
    };
    if (!(*bus)->call(pid_params, name_body,
                      [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                          pid_done = true;
                          if (!reply || reply->header().signature != "u") {
                              return;
                          }
                          dbus::Reader reader = reply->reader();
                          const auto value = reader.uint32();
                          if (!value || !reader.finish()) {
                              return;
                          }
                          pid = *value;
                          pid_ok = true;
                      })) {
        return {};
    }
    if (!dbus::run_until(**bus, [&] { return pid_done; }, deadline) || !pid_ok || pid == 0) {
        return {};
    }

    std::string program = read_whole(std::format("/proc/{}/comm", pid));
    while (!program.empty() && (program.back() == '\n' || program.back() == '\r')) {
        program.pop_back();
    }
    return program.empty() ? std::string{"another program"} : program;
}

}  // namespace nordend::platform
