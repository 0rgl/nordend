#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/entry.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/fs/storage_kind.hpp"

namespace nordend::fs {

struct ReadOptions {
    // Entries per chunk: the first chunk is small so a view can draw at once, then chunks double
    // up to the maximum to keep the number of hand-offs low.
    std::size_t first_chunk{128};
    std::size_t max_chunk{4096};
    // When set, Entry::mime is filled from the kind and the name (no file is opened).
    std::shared_ptr<const MimeDatabase>
        mime{};  // NOLINT(readability-redundant-member-init): GCC's -Wmissing-field-initializers
    // Entry::sort_key made too, for a list that is sorted.
    bool sort_keys{true};
    // The mounts a folder may expect (tests: another file, or none when empty): where one is
    // missing, the folder at it or under it is not listed (missing_mount()).
    std::filesystem::path fstab{"/etc/fstab"};
    // Mount table used to recognize read-only phone and camera mounts.
    std::filesystem::path mount_table{"/proc/self/mountinfo"};
    // Set by load_directory: past share_after entries on a solid-state disk, idle workers read
    // details too. on_chunk is then called from several threads at once, in any order.
    core::WorkerPool* pool{nullptr};
    std::size_t share_after{1024};
    StorageKind (*storage)(const std::filesystem::path& path){storage_kind};  // tests: another
    // When set, each chunk is sorted on its worker before delivery.
    std::optional<SortOrder> sort_order{};  // NOLINT(readability-redundant-member-init)
};

struct ReadResult {
    std::error_code error;   // opening or reading the directory failed (EACCES, ENOENT, ...)
    std::size_t count{0};    // entries delivered
    bool writable{true};     // the user can create or rename entries in the directory
    bool phone{false};       // on a read-only phone or camera mount (fs::is_phone_path)
    bool phone_root{false};  // root directory of a mounted phone or camera
    bool gvfs_share{false};  // on a gvfs network share (fs::is_gvfs_share_path)
    bool cut_short{false};   // some entries may be missing (fs::cut_listing)
    // Why it is not listed, in words, when error alone would not say: a share or a disk fstab
    // mounts there or above is not mounted (ENODEV), so what shows would be the disk beneath.
    std::string problem;
};

// Reads a directory on the calling thread (blocking: workers only), "." and ".." excluded, in
// on-disk order. Each entry is stat'ed before it is delivered; one that vanishes meanwhile is
// skipped. Stops early, without delivering the partial chunk, when token is cancelled. on_chunk
// is not called after it returns.
ReadResult read_directory(const std::filesystem::path& path, const core::CancelToken& token,
                          const ReadOptions& options,
                          const std::function<void(std::vector<Entry> chunk)>& on_chunk);

// Reads the named entries of a directory (blocking: workers only), same fields as
// read_directory. An entry that does not exist (any more) is nullopt; so is every entry when the
// directory itself cannot be opened.
std::vector<std::optional<Entry>> read_entries(const std::filesystem::path& path,
                                               const std::vector<std::string>& names,
                                               const ReadOptions& options);

// The folders in a folder, as the sidebar's tree shows them.
struct Subfolders {
    std::error_code error;           // the folder could not be opened or read
    std::vector<std::string> names;  // natural order (natural_compare), hidden ones too
    std::size_t more{0};             // folders left out past the limit
    std::uint64_t device{0};         // the folder itself, as opened (links followed)
    std::uint64_t inode{0};
};

// Reads the folders in a folder (blocking: workers only), links to folders included. readdir's
// type decides when the file system gives one; only links and entries of unknown type are
// stat'ed. Keeps the first limit names in natural order and counts the rest. Stops early, with
// nothing, when token is cancelled.
Subfolders read_subfolders(const std::filesystem::path& path, const core::CancelToken& token,
                           std::size_t limit);

// read_directory on a worker: on_chunk and on_done run on the loop thread, on_done last; chunks
// that wait for the loop together come as one. Cancel the returned token to stop; nothing more is
// delivered after that.
core::CancelToken load_directory(core::WorkerPool& pool, std::filesystem::path path,
                                 std::function<void(std::vector<Entry> chunk)> on_chunk,
                                 std::function<void(const ReadResult& result)> on_done,
                                 ReadOptions options = {});

// Off-loop overload of load_directory using a weak WorkerPool::Handle and caller-owned CancelToken.
bool load_directory(const core::WorkerPool::Handle& pool, core::CancelToken token,
                    std::filesystem::path path,
                    std::function<void(std::vector<Entry> chunk)> on_chunk,
                    std::function<void(const ReadResult& result)> on_done,
                    ReadOptions options = {});

}  // namespace nordend::fs
