#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "nordend/core/worker_pool.hpp"

// Copying and moving files: the engine behind Ctrl+V. Blocking, long: run it on a thread of its
// own (TransferQueue does).
namespace nordend::fs {

enum class TransferKind : std::uint8_t {
    copy,
    move,
    trash,        // run_trash (trash.hpp): destination is the home trash
    restore,      // run_restore (trash.hpp): names are paths in a trash's files/
    erase,        // run_erase (erase.hpp): deleted for good; destination unused
    empty_trash,  // run_erase: names are trashes, everything in them goes
    compress,     // run_compress (compress.hpp): one archive of the names, in destination
    link,         // run_link (links.hpp): a symbolic link to each name, in destination
    swap,         // run_swap (trash.hpp): TransferRequest::kept trade places with the trash
};

// A file as it was, to tell later whether the one at its path is still it. No device number: a disk
// may get another when it is mounted again. inode 0: not known.
struct FileId {
    std::uint64_t inode{0};
    std::int64_t size{0};
    std::int64_t modified{0};  // nanoseconds

    bool operator==(const FileId&) const = default;
};

// A file placed where another one was, which went to the trash of its disk; or one placed
// together with such a file (its sidecar, or the photo of a sidecar that replaced one).
struct KeptFile {
    std::filesystem::path from;
    std::filesystem::path to;
    std::filesystem::path trashed;  // the replaced file, in the trash's files/; empty: none was
    FileId was;                     // that file
    // What an undo of the undo finds in its way: the file now at to (a move: the one that came
    // back at from).
    FileId there;
    bool sidecar{false};  // of the last file before it that is not one

    bool operator==(const KeptFile&) const = default;

    // What tells it from the others of an operation: `to` may have been taken twice.
    [[nodiscard]] const std::filesystem::path& key() const {
        return trashed.empty() ? to : trashed;
    }
};

// A name inside a moved folder that the disk refused.
struct ChangedName {
    std::string path;  // where the entry is now
    std::string name;  // the one it had

    bool operator==(const ChangedName&) const = default;
};

class UndoBatch;  // undo_batch.hpp

struct TransferRequest {
    TransferKind kind{TransferKind::copy};
    std::filesystem::path source;  // the folder the items are in
    // Copy, move, trash, erase and compress take items of the folders below it too
    // ("Trip/P1.ORF"), all on one disk: the caller makes a request for each (by_disk()).
    std::vector<std::string> names;
    std::filesystem::path destination;  // the folder they go to
    // Tests: move by copying and deleting even on one file system (the path between disks).
    bool force_copy{false};
    // Tests: trash into this top directory's trash, as if the items were on another disk.
    std::filesystem::path trash_top{};  // NOLINT(readability-redundant-member-init): GCC wants one
                                        // for designated initializers that leave it out
    // Tests: the mount table a move or a permanent delete reads (/proc/self/mountinfo's format),
    // to stand a folder in for a mounted disk.
    std::filesystem::path mount_table{"/proc/self/mountinfo"};
    // Tests: the mounts a destination may be in (/etc/fstab's format); none when empty.
    std::filesystem::path fstab{"/etc/fstab"};
    // Threads copying a folder's files at once; 0: Nordend's choice. Tests and measurements.
    std::size_t threads{0};
    // An undo of a move: the destination (where the items came from) is made again when that
    // move took the folder away, emptied by a merge.
    bool make_destination{false};
    // A retry of a move: empty source folders from source up to this moved item (inclusive) are
    // removed with rmdir once the move finishes. Empty: none.
    std::filesystem::path prune_to{};  // NOLINT(readability-redundant-member-init)
    // A retry: sidecars picked up from the source folder (not in names) whose target name is
    // already taken in the destination are skipped rather than causing a conflict.
    bool skip_taken_sidecars{false};
    // Names some of the items take in the destination instead of their own (an undo of a move that
    // changed them). Their sidecars follow.
    std::map<std::string, std::string> new_names{};  // NOLINT(readability-redundant-member-init)
    // An undo of a move: names to give back inside the items, by their paths in source.
    std::vector<ChangedName> give_back{};  // NOLINT(readability-redundant-member-init)
    // copy, move, link: the home trash, where a file replaced on its disk goes (another disk's go
    // to that disk's trash). Empty: replaced files are gone.
    std::filesystem::path trash{};  // NOLINT(readability-redundant-member-init)
    // swap: the files to swap. move: an undo or redo of one that replaced files; names are the
    // files at KeptFile::to, taking the sidecars given here, and no others, along.
    std::vector<KeptFile> kept{};  // NOLINT(readability-redundant-member-init)
    // An undo or a redo. restore: a sidecar trashed before its photo went stays in the trash.
    bool undo{false};
    std::shared_ptr<UndoBatch> batch{};  // of that undo; the queue runs the request through it
    // move, trash: sidecars that stay when their photo goes (TransferResult::strangers), as source
    // and names put together give them.
    // restore: files in the trash that have nothing to do with names: the undo swaps them.
    std::vector<std::filesystem::path> strangers{};  // NOLINT(readability-redundant-member-init)
    // How many of TransferResult::changed_names to keep. Tests lower it.
    std::size_t most_changed_names{10'000};
    // How many of TransferResult::failed to keep; past it the list is cleared. Tests lower it.
    std::size_t most_failed{10'000};
    // A copy out of an archive (source inside one): the items go into a new folder of this name
    // in the destination ("x 2" when taken) instead of straight into it.
    std::string extract_into{};  // NOLINT(readability-redundant-member-init): as trash_top
    // A copy out of an archive, for the words people read ("Extracting"); the queue finds out by
    // itself which copies are.
    bool from_archive{false};
    // Extracting the whole archive ("Extract Here"): warn if unsafe names were left out.
    bool whole_archive{false};
    // empty_trash: the items asked about (ErasePlan::items); one trashed since stays. Empty: all.
    std::vector<std::filesystem::path> only{};  // NOLINT(readability-redundant-member-init)
    // compress: the archive's name, and its kind (a zip, else a tar.gz).
    std::string archive_name{};  // NOLINT(readability-redundant-member-init): as trash_top
    // compress: the folder source is below, as in rename_paths(); empty: not looked at.
    std::filesystem::path root{};  // NOLINT(readability-redundant-member-init): as trash_top
    bool tar_gz{false};
};

// What to do with an item whose name is taken in the destination.
enum class Resolution : std::uint8_t {
    replace,    // the old one goes (Conflict::kept: to the trash); folders are merged
    skip,       // this item stays where it is
    keep_both,  // the new one takes a free name: "P1 2.ORF", "Trip 2"
    cancel,     // stop here; what is done stays done
};

struct Conflict {
    std::string name;  // in the destination
    std::filesystem::path destination;
    bool directory{false};         // the item is a folder
    bool target_directory{false};  // the name taken is a folder's
    bool merge{true};              // folders may be merged (Replace); not when restoring
    bool kept{false};              // a file replaced goes to the trash, else it is gone
    bool leaves_empty{false};      // an undo: replace trashes the file, nothing takes its place
    // Not a name taken: a question before going on (an archive that unpacks to far more than it
    // weighs); replace answers go on, anything else stops.
    std::string question{};  // NOLINT(readability-redundant-member-init): as trash_top
};

struct TransferProgress {
    bool preparing{false};  // still adding up the sizes
    std::uint64_t bytes_done{0};
    std::uint64_t bytes_total{0};  // 0 for a move on one disk: nothing is copied
    std::size_t files_done{0};
    std::size_t files_total{0};
    std::string current;    // the item being transferred
    bool uploading{false};  // an active upload that pauses only between files
};

// An item a transfer placed: where it was and where it is now (undo needs both).
struct PlacedItem {
    std::filesystem::path from;
    std::filesystem::path to;

    bool operator==(const PlacedItem&) const = default;
};

struct TransferResult {
    // Set when nothing was done because the request cannot work: "Not enough space: ...",
    // "Cannot copy Trip into itself".
    std::string refused;
    std::vector<std::string> placed;  // the items' names in the destination, as given
    // The same items, sidecars left out (they follow their photo): copied or moved from where to
    // where; trashed from their place to the trash's files/; restored from files/ to their place.
    std::vector<PlacedItem> items;
    // copy, move, restore: sidecars that were beside the names of photos among items before those
    // came. An undo leaves them.
    std::vector<std::filesystem::path> strangers;
    // Of an undo or a redo: what is done, and what is gone for good, so that the next one takes
    // only the rest. Items as source and names give them, kept files by KeptFile::key().
    std::vector<std::filesystem::path> settled;
    // Its sidecars whose photo went without them: from where they were to go, to where they are.
    std::vector<PlacedItem> left;
    // An undo's request that did not start: UndoBatch.
    bool not_run{false};
    // erase, empty_trash: the items deleted for good (sidecars left out), and those of them that
    // were folders.
    std::vector<std::filesystem::path> erased;
    std::vector<std::filesystem::path> erased_folders;
    // Files that took the place of one that went to the trash, and those placed with them: not in
    // items.
    std::vector<KeptFile> kept;
    // swap, move: where replaced files came back from the trash, one for each photo and its
    // sidecars. restore: those that replaced a file.
    std::vector<std::filesystem::path> brought_back;
    // swap, move: replaced files no longer in the trash; those in their place stay.
    std::size_t gone{0};
    // Files that took the place of one that was there (the old one is gone): not in items, an
    // undo cannot bring the old one back. Inside a merged folder, items holds what the merge
    // made there, not the folder.
    std::size_t replaced{0};
    std::size_t renamed{0};  // written under another name, as the disk refuses theirs
    // A move's, inside the folders among items: what an undo gives back, and how many more there
    // were than most_changed_names.
    std::vector<ChangedName> changed_names;
    std::size_t changed_names_lost{0};
    std::size_t not_given_back{0};  // of TransferRequest::give_back: these names stay changed
    std::size_t files_done{0};
    std::uint64_t bytes_done{0};
    std::vector<std::string> errors;    // "Trip/P1.ORF: Permission denied"
    std::vector<std::string> warnings;  // non-fatal copy warnings with filename
    // copy, move: items that failed and may succeed on retry, at the lowest level (file, link,
    // or whole folder when it could not be opened, created or listed). Empty on cancel, refusal,
    // undo, archive extraction, or when more than TransferRequest::most_failed items fail.
    std::vector<PlacedItem> failed;
    bool cancelled{false};
    // Copied onto an rclone mount (an undo would only move the uploads around the server), or
    // moved off one between disks (an undo would have to move them into it); or copied onto a
    // gvfs or MTP mount, which has no trash.
    bool no_undo{false};
    // Cancelled or timed-out remote upload still finishing on the server, to be removed later.
    bool background_cleanup{false};
    // trash: top directory of the trash used when it is not a mount point (e.g. a nested btrfs
    // subvolume), so it can be remembered in state.toml.
    std::filesystem::path trash_top{};  // NOLINT(readability-redundant-member-init)
};

enum class UploadStatus : std::uint8_t {
    not_applicable,  // fall back to the regular copy path
    done,            // uploaded to part_path
    cancelled,       // cancelled via CancelToken
    failed,          // failed; error says why (without filename)
};

struct UploadRequest {
    int source_fd{-1};                    // already opened O_NOFOLLOW regular file descriptor
    std::filesystem::path mount_point{};  // NOLINT(readability-redundant-member-init)
    std::string remote_path{};            // NOLINT(readability-redundant-member-init)
    std::filesystem::path part_path{};    // NOLINT(readability-redundant-member-init)
    std::uint64_t size{0};
};

struct UploadResult {
    UploadStatus status{UploadStatus::not_applicable};
    std::string error{};  // NOLINT(readability-redundant-member-init)
    bool background_cleanup{false};
    // False when the failure proves this upload never created part_path (e.g. target already
    // existed), so the caller must not unlink part_path.
    bool may_have_created{true};
};

struct TransferCallbacks {
    using Upload =
        std::function<UploadResult(const UploadRequest& request, const core::CancelToken& token,
                                   const std::function<void(std::uint64_t)>& progress)>;

    std::function<void(const TransferProgress&)> progress;  // often: throttle it
    // Asked for every taken name, on the transfer's thread; it may block until the user answers.
    std::function<Resolution(const Conflict&)> resolve;
    // Blocks while the transfer is paused; returns early on resume or cancellation. Safe from any
    // worker thread of the transfer.
    std::function<void()> wait_if_paused{};  // NOLINT(readability-redundant-member-init):
                                             // designated initializers leave it out
    // One of the transfer's threads starts to wait for the others (false), or goes on (true). The
    // thread it runs on is at work from the start, those that copy once they say so. Any thread.
    std::function<void(bool)> at_work{};  // NOLINT(readability-redundant-member-init)
    // Optional direct upload for destinations that bypass FUSE writes (WebDAV via gvfs Push).
    Upload upload{};  // NOLINT(readability-redundant-member-init)
};

// Waits while the transfer is paused, then reports whether it has been cancelled.
[[nodiscard]] inline bool transfer_stopped(const core::CancelToken& token,
                                           const TransferCallbacks& callbacks) {
    if (callbacks.wait_if_paused) {
        callbacks.wait_if_paused();
    }
    return token.cancelled();
}

// Copies or moves request.names from request.source into request.destination.
//
// - A move on one file system is a rename (instant); a copy, or a move between file systems,
//   copies the data (copy_file_range, else read/write) in pieces into a hidden temporary file
//   (".nordend-part-XXXXXX") renamed to its name only when complete, so a cancelled or failed
//   copy leaves nothing half-written under a real name. A new folder is built the same way, as a
//   whole, the files inside it written under their own names (nobody sees them before the
//   folder's rename) by a few threads at once; the folders' permissions and dates are set once
//   every file in them has arrived. Permissions, access and modification times and symbolic
//   links are kept. A source file is opened without following links and must still be the file
//   first looked at ("changed while being copied").
// - Between file systems a source is deleted only after its copy is complete and flushed to disk
//   (fsync), and a folder only if all of it arrived.
// - Moving off a share (nfs, nfs4, cifs, smb3, fuse.sshfs) renames each original to a hidden name
//   first, checks it again without ctime, and puts it back (numbered if taken) if it changed.
// - A regular file takes its darktable sidecars along (sidecars_of), named after its new name;
//   a conflict on any of them is a conflict on the file. Loose files are copied by the same
//   threads, each with its sidecars (only once it arrived), while the next ones are looked at
//   (conflicts asked one at a time, the names given claimed at once); placed keeps the order.
// - Taken names go to callbacks.resolve, except a copy into its own folder and a name another
//   item of the request has there (from another folder): always keep_both.
//   A file never replaces a folder, nor a folder a file.
// - A replaced file goes to the trash of its disk (request.trash), swapped with the new one in
//   one step (RENAME_EXCHANGE), so its name is never missing; on exFAT and NTFS, in two. When the
//   trash does not take it, it stays and the new one is an error. Conflict::kept is false, and a
//   replaced file gone, where its disk has no trash: network mounts, a folder on another mount
//   than the trash of its disk (a nested btrfs subvolume, a bind mount).
// - Refused before anything is done: a folder into itself or below, or a copy bigger than the
//   free space. A move into the same folder does nothing.
// - Cancellation (token) is checked between pieces of a file and between files.
// - Onto an rclone mount (fuse.rclone), where a rename is a move on the server that some remotes
//   refuse, a copy writes each item under its own name at once (O_EXCL, mkdir): a failed or
//   cancelled one stays there, incomplete, and is said to. A move into it and a file replacing
//   another are refused; folders still merge. Nothing of it can be undone (no_undo), nor a move
//   off an rclone mount between disks.
// - On a gvfs or kio-fuse mount, or a phone's or camera's (MTP, PTP), items are only copied: a
//   move from or to it and a file replacing another there are refused. A copy onto it cannot be
//   undone.
// - Where a file system refuses RENAME_NOREPLACE (NTFS-3G, FUSE), a file takes its name through
//   a hard link, which never replaces either; only without hard links is the name checked first.
// - Copied onto FAT, exFAT or NTFS, at any depth, a name gets "_" for each \ : * ? " < > | and
//   control character and for a dot or space at its end ("02:11" becomes "02_11"), numbered when
//   another item of its folder has that name. renamed counts them.
// - give_back is done last, by renames that never replace: a name that cannot be given leaves the
//   file under the one it has.
[[nodiscard]] TransferResult run_transfer(const TransferRequest& request,
                                          const core::CancelToken& token,
                                          const TransferCallbacks& callbacks);

struct SourceItems {
    std::filesystem::path folder;
    std::vector<std::string> names;  // or paths below folder
};

// One request's items for each disk, so that equal names are seen together. What is reached
// through a link stays apart, as transfers refuse it. Blocking.
[[nodiscard]] std::vector<SourceItems> by_disk(const std::vector<std::filesystem::path>& paths);

// Requests that repeat only the items in failed from original, keeping original's source and
// settings, one per destination folder and prune_to root, with renamed target names in new_names.
// Blocking.
[[nodiscard]] std::vector<TransferRequest> retry_requests(const TransferRequest& original,
                                                          const std::vector<PlacedItem>& failed);

// "3.4 GB", as the status bar writes sizes (decimal units).
[[nodiscard]] std::string human_size(std::uint64_t bytes);

// The first free name in directory for name: "P1 2.ORF", "P1 3.ORF"... (a folder: "Trip 2"),
// with the names its sidecars would take free too.
[[nodiscard]] std::string free_name(const std::filesystem::path& directory, const std::string& name,
                                    bool folder, const std::vector<std::string>& sidecars);

// For tests: whether a file system with statfs f_type magic and mountinfo type mount_type is
// synced whole at the end of a copy (FAT, exFAT, NTFS, and local block FUSE such as ntfs-3g).
[[nodiscard]] bool synced_whole_type(std::uint64_t magic, std::string_view mount_type) noexcept;

// For tests: finishes removing a moved file set aside under hidden in dir — unlinks it if it
// still matches seen (without ctime), otherwise restores it under name (or a numbered name) and
// returns the error text (empty on success).
[[nodiscard]] std::string finish_aside(int dir, const std::string& name, const std::string& hidden,
                                       const struct stat& seen);

// True when a phone or camera reported 0 B or 4 294 967 295 B (UINT32_MAX), which MTP/PTP
// devices often report instead of a file's real size.
[[nodiscard]] constexpr bool is_suspicious_phone_size(std::uint64_t size) noexcept {
    return size == 0U || size == 4'294'967'295ULL;
}

// Free-space fields from statvfs(), used to check whether a copy or extraction fits.
struct DiskSpace {
    std::uint64_t blocks{0};
    std::uint64_t available{0};
    std::uint64_t fragment_size{0};
};

// Refusal message when needed bytes exceed reported free space; empty when it fits or when the
// file system reports no total blocks (blocks == 0).
[[nodiscard]] std::string space_refusal(DiskSpace space, std::uint64_t needed);

}  // namespace nordend::fs
