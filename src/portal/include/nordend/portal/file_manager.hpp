#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"

// org.freedesktop.FileManager1 (issue #16): what browsers and other applications call for "Show
// in Folder". nordend-portal --file-manager1 serves it once `nordend --set-file-manager` has put
// its service file in the user's dbus-1/services; each call starts one `nordend`.
// https://www.freedesktop.org/wiki/Specifications/file-manager-interface/
namespace nordend::portal {

inline constexpr std::string_view kFileManagerName = "org.freedesktop.FileManager1";
inline constexpr std::string_view kFileManagerPath = "/org/freedesktop/FileManager1";
inline constexpr std::string_view kFileManagerInterface = "org.freedesktop.FileManager1";

// Bounds for untrusted callers on the session bus.
inline constexpr std::size_t kMaxPendingLaunches = 16;
inline constexpr std::size_t kMaxShowUris = 1024;
inline constexpr std::size_t kMaxUriBytes = 4096;
inline constexpr std::size_t kMaxStartupIdBytes = 1024;

// Minimum ARG_MAX assumed when sysconf(_SC_ARG_MAX) returns -1 or a smaller value: Linux
// guarantees at least 128 KiB (32 pages) for execve() arguments and environment. argv_budget()
// always uses half of max(sysconf(_SC_ARG_MAX), kFallbackArgvBudget) (at least 64 KiB), leaving
// headroom for the kernel's filename, stack accounting, and auxiliary vectors so Launcher::spawn()
// does not fail with E2BIG after the D-Bus reply has already been sent.
inline constexpr std::size_t kFallbackArgvBudget = std::size_t{128} << 10U;

// Linux MAX_ARG_STRLEN (32 * 4 KiB pages): execve() rejects any single argv or envp string whose
// length including its terminating NUL exceeds 128 KiB.
inline constexpr std::size_t kMaxSingleArgBytes = std::size_t{128} << 10U;

// The three methods, as nordend shows them.
enum class Show : std::uint8_t {
    folders,     // ShowFolders: each folder opened
    items,       // ShowItems: each item's folder, the item selected
    properties,  // ShowItemProperties: the same, the info pane shown with "More details"
};

struct ParsedShowCall {
    std::vector<std::string> uris;
    std::string startup_id;
};

// Parses a ShowFolders / ShowItems / ShowItemProperties call message ("ass"), enforcing bounds.
[[nodiscard]] std::expected<ParsedShowCall, platform::dbus::Error> parse_show_call(
    const platform::dbus::MessageView& message, const platform::dbus::Limits& limits = {});

// nordend's arguments for a call: "--reveal" or "--properties" (none for folders), "--", then
// the local paths of uris in their order (file:// only; others left out). Empty when no URI
// names a local file: nothing to start.
[[nodiscard]] std::vector<std::string> show_arguments(Show show,
                                                      const std::vector<std::string>& uris);

// Total argv + envp budget for launching nordend: always half of sysconf(_SC_ARG_MAX), or half of
// kFallbackArgvBudget when sysconf returns <= 0 or less than kFallbackArgvBudget.
[[nodiscard]] std::size_t argv_budget() noexcept;

// Total execve() byte footprint of argv (starting with the program) and env: sum of
// strlen + 1 + sizeof(char*) for every entry, plus the two terminating null pointers.
[[nodiscard]] std::size_t argv_bytes(const std::vector<std::string>& argv,
                                     const std::vector<std::string>& env) noexcept;

// True when argv and env fit within budget and no single string exceeds kMaxSingleArgBytes
// (including its terminating NUL).
[[nodiscard]] bool argv_fits(const std::vector<std::string>& argv,
                             const std::vector<std::string>& env,
                             std::size_t budget = argv_budget()) noexcept;

// org.freedesktop.FileManager1 on server at kFileManagerPath: each call answers at once
// (Firefox gives up after a second, and opens the folder itself then) and starts program with
// show_arguments, the caller's startup_id as XDG_ACTIVATION_TOKEN (and DESKTOP_STARTUP_ID) when
// it gave one. Loop thread only; loop and server outlive it.
class FileManager {
public:
    FileManager(core::EventLoop& loop, platform::dbus::ObjectServer& server,
                std::filesystem::path program);
    ~FileManager();

    FileManager(const FileManager&) = delete;
    FileManager& operator=(const FileManager&) = delete;
    FileManager(FileManager&&) = delete;
    FileManager& operator=(FileManager&&) = delete;

    // Called once nothing has been asked for `after` (from now, or since the last call): the
    // service closes then.
    void set_idle_handler(std::chrono::milliseconds after, std::function<void()> idle);

    // How many nordend processes it has started (tests).
    [[nodiscard]] std::size_t started() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace nordend::portal
