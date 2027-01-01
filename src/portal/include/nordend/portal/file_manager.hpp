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
#include "nordend/platform/launcher.hpp"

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

using platform::argv_budget;
using platform::argv_bytes;
using platform::argv_fits;
using platform::kFallbackArgvBudget;
using platform::kMaxSingleArgBytes;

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
