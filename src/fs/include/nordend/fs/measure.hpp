#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <utility>

#include "nordend/core/worker_pool.hpp"

// How big a tree is: what the info pane shows for a folder, what a permanent delete counts before
// asking. Blocking: call it from a worker.
namespace nordend::fs {

struct MeasureOptions {
    // Folders on another file system than the one measured (a disk mounted inside, /proc under /)
    // are counted but not entered.
    bool one_file_system{true};
    // Folders deeper than this are counted but not entered.
    std::size_t max_depth{64};
    // A tree on a network or FUSE file system (NFS, SMB, sshfs) is not walked at all: a stuck
    // server would hold a worker for as long as it is stuck. fuseblk (NTFS, exFAT disks) is local.
    bool skip_remote{true};
    // A symbolic link given to add() is measured as what it points to; links inside the tree are
    // never followed either way.
    bool follow_root{true};
    // How often progress is told, at most.
    std::chrono::milliseconds progress_interval{150};
    // Optional mountinfo path for tests (empty: rely on statfs and /proc/self/mountinfo).
    std::filesystem::path mount_table{};  // NOLINT(readability-redundant-member-init)
};

struct Tally {
    std::uint64_t files{0};        // regular files
    std::uint64_t folders{0};      // the roots included
    std::uint64_t others{0};       // symbolic links, sockets, devices, pipes
    std::uint64_t bytes{0};        // the regular files' sizes (st_size); a hard link counted once
    std::uint64_t unreadable{0};   // folders that could not be listed (permissions)
    std::uint64_t not_entered{0};  // folders left out: on another file system, or too deep
    bool remote{false};            // a root was on a network file system: not walked
    bool cancelled{false};

    [[nodiscard]] std::uint64_t entries() const noexcept { return files + folders + others; }

    // Nothing was left out: bytes is the whole tree.
    [[nodiscard]] bool complete() const noexcept {
        return unreadable == 0 && not_entered == 0 && !remote && !cancelled;
    }
};

// Adds up trees; a file hard-linked from two of them counts once.
class Measurer {
public:
    using Progress = std::function<void(const Tally&)>;

    Measurer(const MeasureOptions& options, const core::CancelToken& token, Progress progress = {});

    // Counts path and, for a folder, everything under it. Something that cannot be examined
    // counts nothing. Polls the token between entries.
    void add(const std::filesystem::path& path);

    [[nodiscard]] const Tally& tally() const noexcept { return tally_; }

private:
    MeasureOptions options_;
    const core::CancelToken& token_;
    Progress progress_;
    Tally tally_;
    std::set<std::pair<dev_t, ino_t>> linked_;
    std::chrono::steady_clock::time_point told_;
};

// One tree, measured with options.
[[nodiscard]] Tally measure(const std::filesystem::path& path, const MeasureOptions& options,
                            const core::CancelToken& token,
                            const Measurer::Progress& progress = {});

// The file system path is on is a network or FUSE one (MeasureOptions::skip_remote); for FUSE,
// /proc/self/mountinfo tells fuseblk apart.
[[nodiscard]] bool is_remote(const std::filesystem::path& path);

// The mount's type in mountinfo's text for the device major:minor ("fuse.sshfs", "fuseblk");
// empty when it is not there.
[[nodiscard]] std::string mount_type_of(std::string_view mountinfo, dev_t device);

// The file system type of the deepest (and last, for stacked mounts) mount in mountinfo holding
// path, matched by path components without touching the disk. Empty when none matches.
[[nodiscard]] std::string mount_type_at(std::string_view mountinfo,
                                        const std::filesystem::path& path);

// Phones and cameras (MTP, PTP) and everything opened through gvfs or kio-fuse: a write that
// failed may be told as done and a size may be wrong, so no original is removed or replaced on
// their word.
[[nodiscard]] bool takes_copies_only(std::string_view mount_type);
[[nodiscard]] bool takes_copies_only(dev_t device);

// True when path is on a phone or camera, by mountinfo's text alone: the device is never asked.
// follow_last false judges a link itself and not where it leads.
[[nodiscard]] bool is_phone_path(std::string_view mountinfo, const std::filesystem::path& path,
                                 bool follow_last = true);

// Resolves local symlinks in path using mountinfo without stat'ing across remote or FUSE mounts.
// Returns empty on relative path, symlink loop, or unreadable link.
[[nodiscard]] std::filesystem::path resolve_local_path(std::string_view mountinfo,
                                                       const std::filesystem::path& path,
                                                       bool follow_last = true);

// True when path's text lands on a fixed non-FUSE local mount in mountinfo, without touching disk.
[[nodiscard]] bool is_fast_local_path(std::string_view mountinfo,
                                      const std::filesystem::path& path);

// Resolves local symlinks via readlink alone while staying on fixed non-FUSE local mounts; returns
// empty for virtual, remote, FUSE, autofs, removable, relative, or looping paths.
[[nodiscard]] std::filesystem::path resolve_fast_local_path(std::string_view mountinfo,
                                                            const std::filesystem::path& path);

// True when path is the root directory of a mounted phone or camera (e.g. a gvfs mtp: or gphoto2:
// mount root, where an empty folder means the device is locked or in charging-only mode).
[[nodiscard]] bool is_phone_root(std::string_view mountinfo, const std::filesystem::path& path);

// The refusal message shown whenever a write or deletion on a phone or camera is turned away.
[[nodiscard]] std::string phone_read_only_text();

// A destination path inside a gvfs WebDAV share (dav: or davs: under fuse.gvfsd-fuse).
// Empty mount_point when the path is not on such a share.
struct GvfsDavTarget {
    std::filesystem::path mount_point{};  // NOLINT(readability-redundant-member-init)
    std::string remote_path{};            // NOLINT(readability-redundant-member-init)
};

// Recognizes a file path on a gvfs dav/davs share from mountinfo alone, without touching the share.
[[nodiscard]] GvfsDavTarget gvfs_dav_target(std::string_view mountinfo,
                                            const std::filesystem::path& path);

// True when fd is on a gvfs share whose backend omits Unix permissions (WebDAV, Samba, FTP),
// causing gvfsd-fuse to add S_IXUSR to regular files.
[[nodiscard]] bool gvfs_invents_execute(int fd, std::string_view mountinfo);

// True when path, its links followed, is on a gvfs network share: Samba, SFTP, FTP or WebDAV, not
// a phone or camera. Read from mountinfo, without asking the server.
[[nodiscard]] bool is_gvfs_share_path(std::string_view mountinfo,
                                      const std::filesystem::path& path);

struct CutListingLimits {
    std::chrono::milliseconds after{std::chrono::seconds{55}};
    std::filesystem::path mount_table{"/proc/self/mountinfo"};
};

// timed_out when the first read of folder, begun at started, may have ended early: when a server is
// silent for 60 s, gvfsd-fuse gives the names it has as the whole folder, without an error. Only on
// the shares of is_gvfs_share_path(); the server is not asked.
[[nodiscard]] std::error_code cut_listing(std::chrono::steady_clock::time_point started,
                                          const std::filesystem::path& folder);
[[nodiscard]] std::error_code cut_listing(std::chrono::steady_clock::time_point started,
                                          int folder);

// For tests, while no folder is being read.
void set_cut_listing_limits(CutListingLimits limits);

// For tests: the decision is_remote makes from statfs's f_type and the mount's type in mountinfo.
[[nodiscard]] bool is_remote_type(std::int64_t magic, std::string_view mount_type);

// True when a mountinfo filesystem type name is a network or non-block FUSE mount (fuseblk is
// local). Uses the same rules as is_remote_type().
[[nodiscard]] bool is_remote_mount_type(std::string_view mount_type);

// Known network / remote FUSE file system type names from /proc/self/mountinfo
// (e.g. "nfs4", "cifs", "fuse.sshfs", "fuse.rclone"). Adapted from noctalia-dev/luciole (MIT).
[[nodiscard]] bool is_network_fs_type(std::string_view type);

// Known removable-media FUSE file system type names (MTP, PTP, iOS).
// Adapted from noctalia-dev/luciole (MIT).
[[nodiscard]] bool is_removable_fs_type(std::string_view type);

}  // namespace nordend::fs
