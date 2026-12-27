#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/file_watcher.hpp"
#include "nordend/core/worker_pool.hpp"

namespace nordend::fs {

// A place the sidebar lists: a folder worth one click.
struct Place {
    enum class Section : std::uint8_t { places, bookmarks, network, drives };

    Section section{Section::places};
    std::string label;
    std::filesystem::path path;  // empty for a disk not mounted
    std::string_view icon;       // a Tabler icon name

    // A disk (Section::drives) as udisks2 knows it; empty without udisks2.
    struct Disk {
        std::string volume;     // its object
        bool mounted{true};     // false: listed by udisks2, not mounted (path empty)
        bool ejectable{false};  // an external drive, which can be powered off
        bool image{false};      // a disc image (.iso) on a loop device: ejecting lets it go
        // Its file system's UUID (udisks2's IdUUID); empty when it has none.
        std::string uuid{};  // NOLINT(readability-redundant-member-init): as Place::key
        bool locked{false};  // an encrypted volume: it needs its passphrase before mounting
        // Unlocked: the encrypted volume it comes from; the same as volume with no file system.
        std::string encrypted{};  // NOLINT(readability-redundant-member-init): as Place::key
        // Its drive object in udisks2 (empty or "/" when none); partitions on one drive share it.
        std::string drive{};  // NOLINT(readability-redundant-member-init): as Place::key

        bool operator==(const Disk&) const = default;
    };

    Disk disk{};
    // Its name in [sidebar] places_order and places_hidden (core::kPlaceNames): "home",
    // "downloads"...; "filesystem" for the file system in Drives (drives_order, drives_hidden);
    // empty for a bookmark or a mount.
    std::string key{};  // NOLINT(readability-redundant-member-init): GCC wants one for
                        // designated initializers that leave it out

    // A network bookmark (Section::network) from GTK bookmarks, matched to an active gvfs mount.
    struct Network {
        // Sanitized URI without password; credentials are never stored here.
        std::string uri{};            // NOLINT(readability-redundant-member-init)
        std::string scheme{};         // NOLINT(readability-redundant-member-init)
        std::string host{};           // NOLINT(readability-redundant-member-init)
        std::string default_label{};  // NOLINT(readability-redundant-member-init)
        // Share mount root under $XDG_RUNTIME_DIR/gvfs when mounted; empty when disconnected.
        std::filesystem::path mount_point{};  // NOLINT(readability-redundant-member-init)
        bool mounted{false};
        bool connecting{false};
        bool bookmarked{true};      // false: opened from an address, listed while it is connected
        bool needs_rules{false};    // true: USB phone lacking libmtp udev rules (:060101:)
        std::string dbus_id{};      // NOLINT(readability-redundant-member-init)
        std::string object_path{};  // NOLINT(readability-redundant-member-init)

        bool operator==(const Network&) const = default;
    };

    Network network{};

    // A phone or camera in Section::drives mounted through gvfs (or awaiting libmtp rules).
    [[nodiscard]] bool is_gvfs_device() const noexcept {
        return section == Section::drives && (!network.uri.empty() || network.needs_rules);
    }

    bool operator==(const Place&) const = default;
};

// Where the places come from: the home, the XDG config dir and the mount table.
struct PlaceSources {
    std::filesystem::path home;
    std::filesystem::path config_home;  // user-dirs.dirs and gtk-3.0/bookmarks are in it
    std::filesystem::path mountinfo{"/proc/self/mountinfo"};
    // Optional /etc/fstab (set by from_environment()) for x-gvfs-show, x-gvfs-hide and x-gvfs-name.
    std::filesystem::path fstab{};  // NOLINT(readability-redundant-member-init)

    // $HOME, $XDG_CONFIG_HOME (or ~/.config), /etc/fstab.
    [[nodiscard]] static PlaceSources from_environment();
};

// The XDG user dirs in user-dirs.dirs's text ("XDG_PICTURES_DIR=\"$HOME/Pictures\""), by their
// key without XDG_ and _DIR ("PICTURES"), in file order. A dir that is the home itself is left
// out: the spec reads it as disabled.
struct UserDir {
    std::string key;
    std::filesystem::path path;

    bool operator==(const UserDir&) const = default;
};

[[nodiscard]] std::vector<UserDir> parse_user_dirs(std::string_view text,
                                                   const std::filesystem::path& home);

// A /proc file whole (/proc/self/mountinfo): they report a size of 0, so core::read_text_file
// reads nothing; this reads until the end. Empty when it cannot be opened.
[[nodiscard]] std::string read_proc_file(const std::filesystem::path& path);

// The folder of templates "New File" offers: XDG_TEMPLATES_DIR from user-dirs.dirs, or ~/Templates
// without that file (as the sidebar's user dirs); empty when there is none.
[[nodiscard]] std::filesystem::path templates_dir(const PlaceSources& sources);

// The local folders in a GTK bookmarks file ("file:///path%20with%20spaces Label"); other URIs
// (sftp://, smb://) are left out. Without a label, the folder's name.
[[nodiscard]] std::vector<Place> parse_bookmarks(std::string_view text);

// Network bookmarks (smb, sftp, ssh, ftp, ftps, ftpis, dav, davs) in a GTK bookmarks file.
// Passwords are stripped from Place::Network::uri; unknown schemes and duplicates are skipped.
[[nodiscard]] std::vector<Place> parse_network_bookmarks(std::string_view text);

// Whether text starts as a network address does, nextcloud:// included; it may still be malformed.
[[nodiscard]] bool is_network_address(std::string_view text);

// A typed address as a place that is not bookmarked, any password dropped; nullopt when malformed.
// nextcloud://user@server becomes the WebDAV address of the user's files.
[[nodiscard]] std::optional<Place> network_place(std::string_view address);

// Parsed parts of a network share address for display (no password, percent-decoded).
struct NetworkShareInfo {
    std::string kind;  // "Nextcloud", "WebDAV", "Samba", "SFTP", "FTP", or empty
    std::string host;
    std::string user;
    std::string folder;  // relative path without leading or trailing slash

    bool operator==(const NetworkShareInfo&) const = default;
};

[[nodiscard]] NetworkShareInfo network_share_info(std::string_view uri,
                                                  std::string_view fallback_scheme = {},
                                                  std::string_view fallback_host = {});

[[nodiscard]] bool same_network_address(std::string_view a, std::string_view b);

// The address of a folder on a share that gvfs has mounted, from the mount table and the folder's
// path alone; nullopt for any other folder.
[[nodiscard]] std::optional<std::string> network_address_of(std::string_view mountinfo,
                                                            const std::filesystem::path& folder);

// The text with a line for uri at the end; nullopt when it has one.
[[nodiscard]] std::optional<std::string> add_network_bookmark(std::string_view text,
                                                              std::string_view uri);

// Removes network bookmark lines matching uri (ignoring any password in the file).
[[nodiscard]] std::optional<std::string> remove_network_bookmark(std::string_view text,
                                                                 std::string_view uri);

// Renames the network bookmark matching uri, keeping its URI token as written in the file.
[[nodiscard]] std::optional<std::string> rename_network_bookmark(std::string_view text,
                                                                 std::string_view uri,
                                                                 std::string_view label);

// Moves the network bookmark matching uri up (step -1) or down (+1) among shown network bookmarks.
[[nodiscard]] std::optional<std::string> move_network_bookmark(std::string_view text,
                                                               std::string_view uri, int step);

// The GTK bookmarks file: gtk-3.0/bookmarks in config_home (GTK 4 reads the same one).
[[nodiscard]] std::filesystem::path bookmarks_file(const PlaceSources& sources);

// A bookmarks file's text with folder added at the end, its URI as GLib writes it; nullopt when
// it is there already. The other lines stay as they are.
[[nodiscard]] std::optional<std::string> add_bookmark(std::string_view text,
                                                      const std::filesystem::path& folder);

// The text without folder's lines; nullopt when it has none. The other lines stay as they are.
[[nodiscard]] std::optional<std::string> remove_bookmark(std::string_view text,
                                                         const std::filesystem::path& folder);

// The text with folder's bookmark called label: its URI kept as written, the label after it; an
// empty label, or the folder's own name, leaves the line without one (the sidebar then shows the
// folder's name). nullopt when folder has no bookmark. The other lines stay as they are.
[[nodiscard]] std::optional<std::string> rename_bookmark(std::string_view text,
                                                         const std::filesystem::path& folder,
                                                         std::string_view label);

// The text with from's bookmark pointing to to instead (its URI as GLib writes it), keeping its
// label and its place; nullopt when from has none. The caller checks that to has none already.
[[nodiscard]] std::optional<std::string> repoint_bookmark(std::string_view text,
                                                          const std::filesystem::path& from,
                                                          const std::filesystem::path& to);

// The text with folder's bookmark swapped with the shown bookmark before it (step -1) or after it
// (+1); lines the sidebar does not show (sftp://, blank) stay where they are. nullopt when folder
// has none or is already first (last).
[[nodiscard]] std::optional<std::string> move_bookmark(std::string_view text,
                                                       const std::filesystem::path& folder,
                                                       int step);

// True when a mountinfo entry's root field names a bind mount rather than a file system root or
// a btrfs subvolume (where options carry subvol=<root>). Adapted from noctalia-dev/luciole (MIT).
[[nodiscard]] bool is_bind_mount(std::string_view root, std::string_view options);

// A mount /etc/fstab or a systemd .mount unit declares: what is mounted there and where.
struct FstabMount {
    std::string source;
    std::filesystem::path point;
    std::string type{};  // NOLINT(readability-redundant-member-init): GCC wants one

    bool operator==(const FstabMount&) const = default;
};

// fstab's mounts, their points absolute and normalised, octal escapes decoded; "/", swap and the
// file systems in memory (tmpfs, proc...) left out: only disks and shares.
[[nodiscard]] std::vector<FstabMount> fstab_mounts(std::string_view fstab);

// Replaces the snapshot of network mounts reported by systemd. Called on the loop thread;
// workers read the latest snapshot from missing_mount() without D-Bus or blocking I/O.
void set_systemd_mounts(std::vector<FstabMount> mounts);

// Current snapshot of systemd network mounts (immutable once published).
[[nodiscard]] std::shared_ptr<const std::vector<FstabMount>> systemd_mounts();

// The system's fstab.
inline constexpr const char* kFstab = "/etc/fstab";

// The mount the fstab file (read again only when it changed; none when empty) or the published
// systemd snapshot has at folder or at a folder above it, by name, where nothing is mounted now
// (or only the automount waiting for it): what is in folder is on the disk beneath, and what is
// written there would land on it. An fstab entry takes precedence over a systemd entry at the same
// point. nullopt when every one is mounted; in a container kFstab is skipped (its fstab is the
// image's), while systemd mounts still apply if any were published.
// Blocks on a dead share: workers only.
[[nodiscard]] std::optional<FstabMount> missing_mount(const std::filesystem::path& fstab,
                                                      const std::filesystem::path& folder);

// What a refused copy, move or extraction says about missing_mount()'s mount.
[[nodiscard]] std::string unmounted_text(const FstabMount& mount);

// The mount points in /proc/self/mountinfo's text under /run/media, /media and /mnt (plus entries
// marked x-gvfs-show, minus bind mounts and x-gvfs-hide). Octal escapes (\040 for a space) decoded;
// x-gvfs-name overrides the label. Optional fstab text supplies x-gvfs-* options stripped by mount.
[[nodiscard]] std::vector<Place> parse_mounts(std::string_view text, std::string_view fstab = {});

// One entry from /proc/self/mountinfo: its mount point (octal escapes decoded) and filesystem type
// (the field after " - ", e.g. "ext4", "nfs4", "fuse.sshfs", "fuseblk").
struct MountEntry {
    std::filesystem::path point;
    std::string type;
};

// Every mount in /proc/self/mountinfo's text, in file order, network and automount ones too.
[[nodiscard]] std::vector<MountEntry> every_mount(std::string_view text);

// Every mount point in /proc/self/mountinfo's text (its fifth field), octal escapes decoded,
// network and automount ones too.
[[nodiscard]] std::vector<std::filesystem::path> every_mount_point(std::string_view text);

// The points (every_mount_point()'s) at path or under it, by name: path as the mount table has it,
// absolute, its folders' links resolved.
[[nodiscard]] std::vector<std::filesystem::path> mounts_within(
    const std::filesystem::path& path, std::span<const std::filesystem::path> points);

// fd (O_PATH will do), name in the folder parent (a descriptor, or AT_FDCWD with name a path), is
// where a file system is mounted: the root of one, a bind mount too (statx()'s
// STATX_ATTR_MOUNT_ROOT; on kernels before 5.8, another device than parent's, so a btrfs
// subvolume counts). True when it cannot tell.
[[nodiscard]] bool is_mount_root(int fd, int parent, const std::string& name);

// is_mount_root() of name in parent, opened without following a link or triggering an automount.
[[nodiscard]] bool is_mount_point_at(int parent, const std::string& name);

// Every place, in the order the sidebar shows them: home, the user dirs that exist (Desktop,
// Documents, Downloads, Music, Pictures, Videos; without user-dirs.dirs, the folders with those
// names in the home), the trash, the bookmarks, then the drives: the file system, the mounts.
[[nodiscard]] std::vector<Place> load_places(const PlaceSources& sources);

// The sidebar's own rules from config.toml ([sidebar] places_order ... drives_hidden).
struct SidebarRules {
    // NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers
    std::vector<std::string> places_order{};   // Place::key
    std::vector<std::string> places_hidden{};  // Place::key
    std::vector<std::string> drives_order{};   // a file system's UUID, or a mount point
    std::vector<std::string> drives_hidden{};
    // NOLINTEND(readability-redundant-member-init)

    bool operator==(const SidebarRules&) const = default;
};

// rules with "filesystem" taken out of places_order and places_hidden, where it was before the
// file system moved to Drives (0.14.2): hidden there, it stays hidden in drives_hidden. In
// config.toml (order_shows) a name in both lists was shown, and stays so; the sidebar's menu
// (state.toml) hides a place whatever its order.
[[nodiscard]] SidebarRules with_filesystem_in_drives(SidebarRules rules, bool order_shows);

// name, as [sidebar]'s keys write it, is place's: its key (Places, and "filesystem" in Drives);
// in Drives a mount point, or a file system's UUID in any case.
[[nodiscard]] bool names_place(const Place& place, std::string_view name);

// places with the listed places and drives first, in the order given, and the hidden ones left
// out; a place named in both lists stays. A drive's UUID matches in any case and every mount of
// it; a mount point matches that mount only. The bookmarks stay as they are, and every section
// stays in one piece.
[[nodiscard]] std::vector<Place> arrange_places(std::vector<Place> places,
                                                const SidebarRules& rules);

// What the rules name that is not there now, one line each ("sidebar.drives_hidden: ..."), for
// --check-config: a place that is no folder here, a mount point outside where mounts are listed
// or not mounted, a UUID no disk has (uuid_dir holds a link for each one udev knows).
[[nodiscard]] std::vector<std::string> sidebar_rule_notes(
    const SidebarRules& rules, const PlaceSources& sources,
    const std::filesystem::path& uuid_dir = "/dev/disk/by-uuid");

// The places, kept current: reloaded off the loop thread when something is mounted or unmounted
// (the mount table polls as a priority event) and when user-dirs.dirs or the bookmarks change.
//
// Loop thread only. Must not outlive the loop or the pool.
class PlacesWatcher {
public:
    PlacesWatcher(core::EventLoop& loop, core::WorkerPool& pool, PlaceSources sources,
                  std::function<void()> changed);
    ~PlacesWatcher();

    PlacesWatcher(const PlacesWatcher&) = delete;
    PlacesWatcher& operator=(const PlacesWatcher&) = delete;
    PlacesWatcher(PlacesWatcher&&) = delete;
    PlacesWatcher& operator=(PlacesWatcher&&) = delete;

    [[nodiscard]] const std::vector<Place>& places() const noexcept { return places_; }

    // Reads the places again off the loop thread (Nordend wrote the bookmarks), and starts
    // watching a file whose folder was made meanwhile.
    void reload();

private:
    void watch_files();

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    PlaceSources sources_;
    std::function<void()> changed_;
    std::vector<Place> places_;
    bool loaded_{false};
    bool loading_{false};
    bool again_{false};
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    int mountinfo_fd_{-1};
    core::EventLoop::SourceId mountinfo_source_{0};
    std::vector<std::unique_ptr<core::FileWatcher>> files_;
    std::set<std::filesystem::path> watched_;  // the files in files_
};

}  // namespace nordend::fs
