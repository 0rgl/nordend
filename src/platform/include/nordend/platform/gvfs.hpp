#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/secret.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"
#include "nordend/platform/dbus/writer.hpp"

namespace nordend::platform {

inline constexpr std::size_t kMaxGvfsUriBytes = 4096;
inline constexpr std::size_t kMaxGvfsMounts = 512;
inline constexpr std::size_t kMaxGvfsSpecItems = 64;
inline constexpr std::size_t kMaxGvfsTextBytes = 4096;
inline constexpr std::size_t kMaxGvfsKeyBytes = 128;
inline constexpr std::size_t kMaxGvfsChoices = 32;
inline constexpr std::size_t kMaxGvfsProcesses = 256;

enum class GvfsErrorKind : std::uint8_t {
    none = 0,
    invalid_uri,
    no_gvfs,
    no_backend,
    no_fuse,
    not_supported,
    exists,
    timeout,
    auth_failed,
    cancelled,
    busy,
    other,
};

struct GvfsError {
    GvfsErrorKind kind{GvfsErrorKind::none};
    std::string message;

    [[nodiscard]] explicit operator bool() const noexcept { return kind != GvfsErrorKind::none; }

    bool operator==(const GvfsError&) const = default;
};

// Mirrors gvfs GMountSpec: a canonical mount prefix and key-value items sorted by key.
// Values are raw byte strings without trailing NUL; D-Bus encoding appends the NUL byte.
struct GvfsMountSpec {
    std::string mount_prefix{"/"};
    std::vector<std::pair<std::string, std::string>> items;

    [[nodiscard]] std::string_view get(std::string_view key) const noexcept;

    [[nodiscard]] std::string_view type() const noexcept { return get("type"); }

    void set(std::string key, std::string value);

    bool operator==(const GvfsMountSpec&) const = default;
};

struct ParsedGvfsUri {
    std::string scheme;
    GvfsMountSpec spec;
    std::string path{"/"};
    bool had_password{false};

    bool operator==(const ParsedGvfsUri&) const = default;
};

// One user-visible mount entry from org.gtk.vfs.MountTracker (ListMounts2 / Mounted / Unmounted).
struct GvfsMount {
    std::string dbus_id;
    std::string object_path;
    std::string display_name;
    std::string stable_name;
    std::string icon;
    std::string symbolic_icon;
    // Empty when gvfs-fuse is unavailable; otherwise a direct child of $XDG_RUNTIME_DIR/gvfs.
    std::filesystem::path fuse_mountpoint;
    GvfsMountSpec spec;
    std::string default_location;

    bool operator==(const GvfsMount&) const = default;
};

struct GvfsMountResult {
    GvfsMount mount;
    std::filesystem::path folder;
    // True when this mount() call created the mount rather than finding it already mounted.
    bool created{false};

    bool operator==(const GvfsMountResult&) const = default;
};

// Matches GIO GAskPasswordFlags bit values on the org.gtk.vfs.MountOperation wire interface.
enum class GvfsPasswordFlags : std::uint32_t {
    none = 0,
    need_password = 1U << 0,
    need_username = 1U << 1,
    need_domain = 1U << 2,
    saving_supported = 1U << 3,
    anonymous_supported = 1U << 4,
    tcrypt = 1U << 5,
};

[[nodiscard]] constexpr GvfsPasswordFlags operator|(GvfsPasswordFlags a,
                                                    GvfsPasswordFlags b) noexcept {
    return static_cast<GvfsPasswordFlags>(static_cast<std::uint32_t>(a) |
                                          static_cast<std::uint32_t>(b));
}

[[nodiscard]] constexpr bool has_flag(GvfsPasswordFlags flags, GvfsPasswordFlags bit) noexcept {
    return (static_cast<std::uint32_t>(flags) & static_cast<std::uint32_t>(bit)) != 0U;
}

// Matches GIO GPasswordSave wire values; defaults to never.
enum class GvfsPasswordSave : std::uint32_t {
    never = 0,
    for_session = 1,
    permanently = 2,
};

struct GvfsPasswordPrompt {
    std::string message;
    std::string default_user;
    std::string default_domain;
    GvfsPasswordFlags flags{GvfsPasswordFlags::none};

    bool operator==(const GvfsPasswordPrompt&) const = default;
};

struct GvfsQuestionPrompt {
    std::string message;
    std::vector<std::string> choices;

    bool operator==(const GvfsQuestionPrompt&) const = default;
};

struct GvfsProcessesPrompt {
    std::string message;
    std::vector<std::string> choices;
    std::vector<std::int32_t> pids;

    bool operator==(const GvfsProcessesPrompt&) const = default;
};

// Password stays in core::Secret and is borrowed only during the reply call.
struct GvfsPasswordReply {
    bool aborted{false};
    bool anonymous{false};
    std::string username{};  // NOLINT(readability-redundant-member-init): designated initializers
    std::string domain{};    // NOLINT(readability-redundant-member-init): designated initializers
    const core::Secret* password{nullptr};
    GvfsPasswordSave password_save{GvfsPasswordSave::never};
};

struct GvfsChoiceReply {
    bool aborted{false};
    std::uint32_t choice{0};
};

// Parses smb, sftp, ssh, ftp, ftps, ftpis, dav, davs, mtp, and gphoto2 URIs into a gvfs mount
// spec and path. Strips any password in userinfo (setting had_password) and rejects invalid
// escapes, %00, and %2F in paths.
[[nodiscard]] std::expected<ParsedGvfsUri, GvfsError> parse_gvfs_uri(std::string_view uri);

// Writes a GvfsMountSpec as `(aya{sv})` with NUL-terminated `ay` values.
[[nodiscard]] std::expected<void, dbus::Error> write_gvfs_mount_spec(dbus::Writer& writer,
                                                                     const GvfsMountSpec& spec);

// Checks that raw is a direct child of gvfs_root (no `..`, no nested slashes, no control bytes).
[[nodiscard]] bool validate_gvfs_fuse_path(std::string_view raw,
                                           const std::filesystem::path& gvfs_root,
                                           std::filesystem::path& out);

// True when gvfs refused to unmount because files are open.
[[nodiscard]] bool is_busy_error(const dbus::CallError& error) noexcept;

// Parses an org.gtk.vfs.MountTracker.ListMounts2 reply (`a(sossssssbay(aya{sv})ay)`).
// Bad entries are skipped; structural wire errors or more than kMaxGvfsMounts reject the reply.
[[nodiscard]] std::expected<std::vector<GvfsMount>, dbus::Error> parse_gvfs_mounts(
    const dbus::MessageView& message, const std::filesystem::path& gvfs_root,
    const dbus::Limits& limits = {});

// Parses a Mounted or Unmounted signal body (`(sossssssbay(aya{sv})ay)`).
// Returns accepted = false when the entry is skipped (non-visible or untrusted fields).
struct ParsedGvfsMountSignal {
    bool accepted{false};
    GvfsMount mount;
};

[[nodiscard]] std::expected<ParsedGvfsMountSignal, dbus::Error> parse_gvfs_mount_signal(
    const dbus::MessageView& message, const std::filesystem::path& gvfs_root,
    const dbus::Limits& limits = {});

// Parsers for incoming org.gtk.vfs.MountOperation method calls.
[[nodiscard]] std::expected<GvfsPasswordPrompt, dbus::Error> parse_gvfs_ask_password(
    const dbus::MessageView& message, const dbus::Limits& limits = {});
[[nodiscard]] std::expected<GvfsQuestionPrompt, dbus::Error> parse_gvfs_ask_question(
    const dbus::MessageView& message, const dbus::Limits& limits = {});
[[nodiscard]] std::expected<GvfsProcessesPrompt, dbus::Error> parse_gvfs_show_processes(
    const dbus::MessageView& message, const dbus::Limits& limits = {});

// Default $XDG_RUNTIME_DIR/gvfs root, or empty when XDG_RUNTIME_DIR is unset or relative.
[[nodiscard]] std::filesystem::path default_gvfs_root();

// Session-bus client for gvfs (org.gtk.vfs.Daemon). Tracks active mounts without auto-starting
// gvfsd; starts gvfsd only on mount(). All calls are asynchronous on the loop thread.
//
// Loop thread only. Must not outlive the loop.
class Gvfs {
public:
    static constexpr std::chrono::milliseconds kDefaultReconnectInitial{std::chrono::seconds{1}};
    static constexpr std::chrono::milliseconds kDefaultReconnectMax{std::chrono::seconds{30}};

    struct Timeouts {
        std::chrono::milliseconds call{std::chrono::seconds{25}};
        // Server response limit during mount(); paused while waiting for the user to reply.
        std::chrono::milliseconds mount{std::chrono::seconds{30}};
        // Limit without progress while Push is sending bytes.
        std::chrono::milliseconds push_stall{std::chrono::minutes{2}};
        // Limit waiting for the server to finish after all bytes of Push were sent.
        std::chrono::milliseconds push_finish{std::chrono::minutes{10}};
        // Retry spacing and attempts when a mount has an empty FUSE path while gvfsd-fuse starts.
        std::chrono::milliseconds fuse_retry_interval{std::chrono::milliseconds{250}};
        std::uint8_t fuse_retry_attempts{8};
    };

    using MountId = std::uint64_t;
    using PushId = std::uint64_t;
    using AnswerPassword = std::function<bool(const GvfsPasswordReply&)>;
    using AnswerChoice = std::function<bool(const GvfsChoiceReply&)>;
    using MountDone = std::function<void(const GvfsMountResult& result, const GvfsError& error)>;
    using Done = std::function<void(const GvfsError& error)>;
    using PushProgress = std::function<void(std::uint64_t current, std::uint64_t total)>;
    using PushDone = std::function<void(const GvfsError& error, bool background_cleanup)>;
    using CleanupRunner =
        std::function<void(std::filesystem::path path, std::function<void()> done)>;

    struct PushRequest {
        std::filesystem::path mount_point{};  // NOLINT(readability-redundant-member-init)
        std::string remote_path{};            // NOLINT(readability-redundant-member-init)
        std::filesystem::path part_path{};    // NOLINT(readability-redundant-member-init)
        dbus::UniqueFd source_fd;
        std::uint64_t size{0};
    };

    struct MountCallbacks {
        std::function<void(const GvfsPasswordPrompt&, AnswerPassword)> on_password;
        std::function<void(const GvfsQuestionPrompt&, AnswerChoice)> on_question;
        std::function<void(const GvfsProcessesPrompt&, AnswerChoice)> on_processes;
    };

    // changed runs when mounts() changed.
    Gvfs(core::EventLoop& loop, std::function<void()> changed);
    // Explicit bus address and gvfs root for tests on a private dbus-daemon.
    Gvfs(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
         std::filesystem::path gvfs_root, std::chrono::milliseconds reconnect_initial,
         std::chrono::milliseconds reconnect_max, Timeouts timeouts);

    Gvfs(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
         std::filesystem::path gvfs_root,
         std::chrono::milliseconds reconnect_initial = kDefaultReconnectInitial,
         std::chrono::milliseconds reconnect_max = kDefaultReconnectMax)
        : Gvfs(loop, std::move(changed), bus_address, std::move(gvfs_root), reconnect_initial,
               reconnect_max, Timeouts{}) {}

    ~Gvfs();

    Gvfs(const Gvfs&) = delete;
    Gvfs& operator=(const Gvfs&) = delete;
    Gvfs(Gvfs&&) = delete;
    Gvfs& operator=(Gvfs&&) = delete;

    // True when connected to the session bus (even if gvfsd is not running yet).
    [[nodiscard]] bool available() const noexcept;

    [[nodiscard]] const std::vector<GvfsMount>& mounts() const noexcept;

    // Mounts a URI or MountSpec via MountLocation (activating gvfsd if needed).
    // Returns a non-zero MountId usable with cancel_mount(), or 0 if done ran synchronously.
    MountId mount(std::string_view uri, MountCallbacks callbacks, MountDone done);
    MountId mount(const GvfsMountSpec& spec, std::string_view path, MountCallbacks callbacks,
                  MountDone done);

    // Cancels an in-flight mount immediately, aborts any open prompt, and unmounts the share only
    // when our own MountLocation call still succeeds after gvfs prompted our MountOperation.
    void cancel_mount(MountId id);

    // Unmounts an entry from mounts() without forcing; busy mounts return GvfsErrorKind::busy.
    void unmount(std::string_view dbus_id, std::string_view object_path, Done done);
    void unmount(const std::filesystem::path& fuse_mountpoint, Done done);

    // Off-loop runner for unlinking temporary files after cancelled or timed-out pushes finish.
    void set_cleanup_hooks(CleanupRunner runner, std::function<void()> changed = {});

    // Uploads a file via org.gtk.vfs.Mount.Push for a WebDAV share on mounts().
    // Returns 0 if done ran synchronously (not available, share missing, or invalid path).
    PushId push(PushRequest request, PushProgress progress, PushDone done);

    // Cancels an in-flight push immediately, sends Daemon.Cancel, and cleans up on late reply.
    void cancel_push(PushId id);

    [[nodiscard]] std::size_t pending_cleanups() const noexcept;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> pending_push_mounts() const;
    void abandon_cleanups();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Fills in the path and mount of every network place that is mounted, by whichever program.
[[nodiscard]] std::vector<fs::Place> with_gvfs_mounts(std::vector<fs::Place> places,
                                                      std::span<const GvfsMount> mounts);

// Gvfs made only when there is a network bookmark or a share is mounted, so that without them it
// costs nothing.
//
// Loop thread only. Must not outlive the loop.
class LazyGvfs {
public:
    LazyGvfs(core::EventLoop& loop, std::function<void()> changed);
    LazyGvfs(core::EventLoop& loop, std::function<void()> changed, const dbus::Address& bus_address,
             std::filesystem::path gvfs_root,
             std::chrono::milliseconds reconnect_initial = Gvfs::kDefaultReconnectInitial,
             std::chrono::milliseconds reconnect_max = Gvfs::kDefaultReconnectMax,
             Gvfs::Timeouts timeouts = {});

    ~LazyGvfs();

    LazyGvfs(const LazyGvfs&) = delete;
    LazyGvfs& operator=(const LazyGvfs&) = delete;
    LazyGvfs(LazyGvfs&&) = delete;
    LazyGvfs& operator=(LazyGvfs&&) = delete;

    [[nodiscard]] bool has_client() const noexcept { return client_ != nullptr; }

    [[nodiscard]] Gvfs* client() const noexcept { return client_.get(); }

    [[nodiscard]] core::EventLoop& loop() const noexcept { return loop_; }

    [[nodiscard]] std::shared_ptr<bool> alive_token() const noexcept { return alive_; }

    Gvfs& ensure();

    // with_gvfs_mounts() for the mounts there are; makes no client without network places.
    [[nodiscard]] std::vector<fs::Place> apply(std::vector<fs::Place> places);

    Gvfs::MountId mount(std::string_view uri, Gvfs::MountCallbacks callbacks, Gvfs::MountDone done);
    void cancel_mount(Gvfs::MountId id);
    void unmount(std::string_view dbus_id, std::string_view object_path, Gvfs::Done done);

    void set_cleanup_hooks(Gvfs::CleanupRunner runner, std::function<void()> changed = {});
    [[nodiscard]] std::size_t pending_cleanups() const noexcept;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> pending_push_mounts() const;
    void abandon_cleanups();

private:
    core::EventLoop& loop_;
    std::function<void()> changed_;
    bool explicit_bus_{false};
    dbus::Address bus_address_{};
    std::filesystem::path gvfs_root_;
    std::chrono::milliseconds reconnect_initial_{Gvfs::kDefaultReconnectInitial};
    std::chrono::milliseconds reconnect_max_{Gvfs::kDefaultReconnectMax};
    Gvfs::Timeouts timeouts_{};
    Gvfs::CleanupRunner cleanup_runner_;
    std::function<void()> cleanups_changed_;
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    std::unique_ptr<Gvfs> client_;
};

}  // namespace nordend::platform
