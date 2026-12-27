#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/gvfs.hpp"

namespace nordend::platform {

// True for network share mount types managed on quit (excludes phones, cameras, local mounts).
[[nodiscard]] bool is_disconnectable_share_type(std::string_view type) noexcept;

// One gvfs mount recorded in the session ledger (no credentials or URIs).
struct SessionShare {
    std::string dbus_id;
    std::string object_path;
    std::filesystem::path mount_point;

    bool operator==(const SessionShare&) const = default;
};

// Tracks network shares connected by Nordend across window processes via flock files under
// $XDG_RUNTIME_DIR/nordend (never opened through symlinks, mode 0600).
//
// Each normal window acquires a shared flock on windows.lock (non-blocking at startup; retried up
// to 300 ms on first share use or quit if another window was finishing teardown). On quit, the
// last normal window upgrades to an exclusive lock and claims the shares to disconnect.
class ShareSession {
public:
    // Uses $XDG_RUNTIME_DIR/nordend and /proc/self/mountinfo. When hold_window_lock is false
    // (portal chooser), no window lock is held and take_for_quit() always returns empty.
    explicit ShareSession(bool hold_window_lock = true);

    // Explicit runtime directory and optional mountinfo path for tests.
    ShareSession(std::filesystem::path runtime_dir, bool hold_window_lock = true,
                 std::filesystem::path mountinfo_path = "/proc/self/mountinfo");

    ~ShareSession() = default;

    ShareSession(const ShareSession&) = delete;
    ShareSession& operator=(const ShareSession&) = delete;
    ShareSession(ShareSession&&) = delete;
    ShareSession& operator=(ShareSession&&) = delete;

    [[nodiscard]] bool holds_window_lock() const noexcept { return window_fd_.valid(); }

    // Records a network share newly mounted by Nordend (ignores phones, cameras, invalid fields).
    void record_mount(const GvfsMount& mount);

    // Removes an entry after an explicit unmount.
    void forget_mount(std::string_view dbus_id, std::string_view object_path);

    // Marks a recorded share so it stays connected on quit (e.g. unfinished upload cleanup).
    void keep_mount(std::string_view dbus_id, std::string_view object_path);

    // Marks any recorded share containing any path in paths (resolving local symlinks via
    // mountinfo without touching remote mounts) so it stays connected on quit.
    void keep_for_paths(std::span<const std::filesystem::path> paths);

    // Called by a normal window on quit. If this is the last normal window, claims and clears the
    // ledger and returns the shares eligible to disconnect; returns empty when another window is
    // open, when hold_window_lock was false, or when a prior keep update could not be persisted.
    [[nodiscard]] std::vector<SessionShare> take_for_quit();

private:
    struct LedgerEntry {
        SessionShare share;
        bool keep{false};
    };

    [[nodiscard]] dbus::UniqueFd open_state_dir(bool create_dir, bool* missing = nullptr) const;
    [[nodiscard]] static dbus::UniqueFd open_secure_file(int dir_fd, const char* name, bool create,
                                                         bool* missing = nullptr);
    bool ensure_window_lock(int max_ms);
    bool edit_ledger(bool create, const std::function<bool(std::vector<LedgerEntry>&)>& edit,
                     bool* missing = nullptr);

    std::filesystem::path runtime_dir_;
    std::filesystem::path mountinfo_path_;
    bool window_lock_wanted_{false};
    bool keep_failed_{false};
    dbus::UniqueFd window_fd_;
};

// Disconnects each share in shares that still matches an active gvfs network mount with the exact
// same (dbus_id, object_path), without forcing or prompting, within timeout. Does not contact gvfs
// when shares is empty. Returns the number of shares unmounted cleanly.
std::size_t disconnect_session_shares(std::span<const SessionShare> shares,
                                      std::chrono::milliseconds timeout = std::chrono::seconds{2},
                                      const dbus::Address* bus_address = nullptr,
                                      const std::filesystem::path& gvfs_root = {});

}  // namespace nordend::platform
