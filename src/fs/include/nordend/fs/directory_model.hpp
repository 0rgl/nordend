#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::fs {

// What changed in a DirectoryModel since the last notification. Names, not indices: a view
// looks them up in the listing (and keeps its selection across renames).
struct ModelChange {
    bool reset{false};   // the listing was replaced (open, reload after an overflow, error)
    bool loaded{false};  // the initial load just finished
    std::vector<std::string> added;
    std::vector<std::string> removed;  // in the trash also names that are another item's now
    std::vector<std::string> updated;  // size, date or type changed
    std::vector<std::pair<std::string, std::string>> renamed;  // old name, new name
    // Search results: where the first entry removed was, now the one after it (or the end).
    std::optional<std::size_t> gap;
};

// One directory as the views see it: a sorted listing, loaded in chunks on workers and kept up
// to date by inotify while open.
//
// The watch starts before the read, so nothing that happens during the load is lost. Events are
// gathered for settle, then the changed names are stat'ed together on a worker and applied in
// one notification: a burst (copying a thousand files) is a few updates, not a thousand, and the
// loop thread does no I/O. Renames inside the directory are reported as renames.
//
// A folder inside an archive ("photos.zip/docs", ROADMAP 0.9.0) is read from the archive's tree
// (archive_tree, on a worker): read-only, not watched.
//
// The trash folder (trash_path()) is listed the same way from every trash (list_trash): entries
// by original name, each one's real place and .trashinfo in trashed(); the trashes' info/
// folders are watched and the whole listing is read again when they change.
//
// Search results (search_path()) are not watched: recheck() and reload() bring them up to date.
//
// Everything runs on the loop thread. Must not outlive the loop, pool or watcher.
class DirectoryModel {
public:
    using ChangeHandler = std::function<void(const ModelChange& change)>;

    static constexpr std::chrono::milliseconds kDefaultSettle{30};

    DirectoryModel(core::EventLoop& loop, core::WorkerPool& pool, DirectoryWatcher& watcher,
                   std::shared_ptr<const MimeDatabase> mime,
                   std::chrono::milliseconds settle = kDefaultSettle);
    ~DirectoryModel();

    DirectoryModel(const DirectoryModel&) = delete;
    DirectoryModel& operator=(const DirectoryModel&) = delete;
    DirectoryModel(DirectoryModel&&) = delete;
    DirectoryModel& operator=(DirectoryModel&&) = delete;

    // Shows another directory: clears the listing (a reset change), watches and loads it.
    void open(std::filesystem::path path);

    // Starts watching and reading a local directory before any DirectoryModel exists; the first
    // DirectoryModel::open() for the same path adopts the watch, buffered events, and entries.
    static void preload(core::WorkerPool& pool, DirectoryWatcher& watcher,
                        std::filesystem::path path, ReadOptions options, SortOrder order = {});

    // Mount table read on workers when checking whether a directory is writable (tests).
    void set_mount_table(std::filesystem::path path) { options_.mount_table = std::move(path); }

    void set_change_handler(ChangeHandler handler) { change_handler_ = std::move(handler); }

    void set_order(SortOrder order);

    // Shows or leaves out the hidden entries, keep shown either way (Listing::set_filter): what
    // leaves the listing is notified as removed, what comes back as added. Entries left out are
    // still watched and kept up to date.
    void set_filter(bool show_hidden, std::string keep);

    // Only what `only` passes (Listing::set_only).
    void set_only(Listing::Only only);

    // The entry called name listed past the filters (Listing::hold).
    void hold(std::string name);

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] const Listing& listing() const noexcept { return listing_; }

    [[nodiscard]] bool loading() const noexcept { return loading_; }

    // True when inotify is watching this directory for live updates.
    [[nodiscard]] bool watching() const noexcept { return watching_; }

    // Counts the changes notified: a new value means the listing changed (or was replaced).
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

    // In the trash folder: the item called name (its real path, original place, deletion date);
    // nullptr elsewhere or for an unknown name.
    [[nodiscard]] const TrashedItem* trashed(const std::string& name) const;

    [[nodiscard]] bool is_trash() const noexcept { return trash_; }

    [[nodiscard]] bool is_search() const noexcept { return !search_.root.empty(); }

    [[nodiscard]] const SearchPlace& search() const noexcept { return search_; }

    // A search is running, the first one or a reload().
    [[nodiscard]] bool searching() const noexcept {
        return is_search() && (loading_ || refresh_running_);
    }

    // Reloads the folder (or re-runs search results while keeping current entries until done).
    void reload();
    // Search results only: looks again at these paths and at what is inside them.
    void recheck(const std::vector<std::filesystem::path>& changed,
                 const std::vector<PlacedItem>& renamed = {});

    // Why the directory cannot be shown (cannot be read, was deleted or moved); empty when fine.
    [[nodiscard]] const std::error_code& error() const noexcept { return error_; }

    // What to tell a person about it: an archive's own words when it is the archive's fault,
    // else error()'s; empty when fine. An archive damaged after some entries shows them and says
    // why here, error() empty.
    [[nodiscard]] std::string problem() const;

    // Stops watching/loading and marks the folder disconnected with a user-facing error message.
    void mark_disconnected(std::string problem);

    // A folder inside an archive: the archive's tree, and the folder's place in it.
    [[nodiscard]] bool is_archive() const noexcept { return archive_tree_ != nullptr; }

    // The user can create or rename entries in the directory (checked on a worker, never on the
    // loop thread; false in the trash, in archives and in a folder not shown for an error).
    [[nodiscard]] bool is_writable() const noexcept { return writable_ && !error_; }

    [[nodiscard]] bool is_phone() const noexcept { return phone_; }

    [[nodiscard]] bool is_phone_root() const noexcept { return phone_root_; }

    // The folder, or the one searched, is on a gvfs network share.
    [[nodiscard]] bool is_gvfs_share() const noexcept { return gvfs_share_; }

    [[nodiscard]] const ArchiveLocation& archive_location() const noexcept { return archive_at_; }

    // The archive's entry for the entry called name in this folder; nullptr for a folder the
    // archive only names, outside archives, or an unknown name.
    [[nodiscard]] const archive::Entry* archive_entry(const std::string& name) const;

    [[nodiscard]] archive::Format archive_format() const noexcept {
        return archive_tree_ ? archive_tree_->format() : archive::Format::unknown;
    }

private:
    void moved(Listing::Moved moved);  // tells the change handler what a filter moved
    void watched(std::error_code error);
    void start_load();
    void finish_load(const ReadResult& result);
    void add_chunk(std::vector<Entry> chunk, const SortOrder* sorted_by = nullptr);
    void loaded();
    void stop();
    [[nodiscard]] SearchOptions search_options() const;
    // Off the pool: a dead network share must not hold its workers.
    void when_root_answers(std::function<void()> then);
    void load_search();
    void start_search();
    void search_whole();
    void search_changed();
    void refresh_search();
    void set_truncated(bool truncated);
    // Makes the listing these entries; changed(name) tells what the entry itself does not.
    ModelChange replace_all(std::vector<Entry> entries,
                            const std::function<bool(const std::string& name)>& changed);
    // The trash folder: read every trash on a worker, then apply the differences.
    struct TrashListing;
    void load_trash();
    void load_archive();
    void fail_with(std::error_code error, std::string problem);
    void apply_trash(TrashListing listing);
    void on_events(const std::vector<DirectoryEvent>& events);
    // A rename of from to to, joined to the one that brought the file to from.
    void add_rename(const std::string& from, const std::string& to);
    void schedule_refresh();
    void refresh();
    void apply(const std::vector<std::string>& names, std::vector<std::optional<Entry>> entries,
               const std::vector<std::pair<std::string, std::string>>& renames);
    void notify(const ModelChange& change);
    void fail(std::error_code error);

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    DirectoryWatcher& watcher_;
    std::shared_ptr<const bool> watcher_alive_;
    ReadOptions options_;
    std::chrono::milliseconds settle_;
    ChangeHandler change_handler_;

    std::filesystem::path path_;
    Listing listing_;
    std::error_code error_;
    bool loading_{false};
    bool watching_{false};
    bool writable_{true};
    bool phone_{false};
    bool phone_root_{false};
    bool gvfs_share_{false};
    bool check_writable_{false};
    std::uint64_t revision_{0};

    DirectoryWatcher::WatchId watch_{0};
    core::CancelToken load_;
    core::CancelToken refresh_job_;
    bool refresh_running_{false};
    core::EventLoop::SourceId settle_timer_{0};

    // Changes seen and not applied yet.
    std::unordered_set<std::string> dirty_;
    std::unordered_map<std::uint32_t, std::string> moved_from_;  // cookie -> old name
    std::unordered_map<std::string, std::string> renames_;       // new name -> old name
    // Names whose last event since the refresh moved them away: still found, they are checked
    // in the listing, as where case does not count (FAT, exFAT, casefold) "A.JPG" finds the file
    // renamed "a.jpg".
    std::unordered_set<std::string> moved_away_;

    SearchPlace search_;

    bool trash_{false};
    std::unordered_map<std::string, TrashedItem> trashed_;  // by name, as listed
    std::unordered_map<std::string, DirectoryWatcher::WatchId> trash_watches_;  // by info/ dir
    bool trash_again_{false};  // changed while being read: read once more

    std::shared_ptr<const ArchiveTree> archive_tree_;
    ArchiveLocation archive_at_;
    std::string problem_;  // the archive's words for what is wrong
};

}  // namespace nordend::fs
