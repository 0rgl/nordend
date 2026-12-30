#include "nordend/fs/directory_model.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/sort.hpp"

namespace nordend::fs {
namespace {

ModelChange reset_change() {
    ModelChange change;
    change.reset = true;
    return change;
}

ModelChange loaded_change() {
    ModelChange change;
    change.loaded = true;
    return change;
}

struct DirCloser {
    void operator()(DIR* dir) const noexcept { closedir(dir); }
};

// Names moved away and still found: gone unless the listing has them as they are spelled. Where
// case does not count (FAT, exFAT, casefold) "A.JPG" finds the file renamed "a.jpg"; after a swap
// (mv --exchange) both names are there.
void drop_unlisted(const std::filesystem::path& path, const std::vector<std::string>& names,
                   const std::unordered_set<std::string>& moved_away,
                   std::vector<std::optional<Entry>>& entries) {
    std::unordered_set<std::string> unlisted;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (entries[i] && moved_away.contains(names[i])) {
            unlisted.insert(names[i]);
        }
    }
    if (unlisted.empty()) {
        return;
    }
    const std::unique_ptr<DIR, DirCloser> dir{opendir(path.c_str())};
    if (!dir) {
        return;  // cannot tell: as found
    }
    while (!unlisted.empty()) {
        errno = 0;
        const dirent* entry = readdir(dir.get());
        if (entry == nullptr) {
            if (errno != 0) {
                return;  // read in part: as found
            }
            break;
        }
        unlisted.erase(entry->d_name);
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (unlisted.contains(names[i])) {
            entries[i].reset();
        }
    }
}

// Calls visit for every entry of listing, those left out too.
template <class Visit>
void visit_all(const Listing& listing, Visit visit) {
    std::ranges::for_each(listing.entries(), visit);
    std::ranges::for_each(listing.hidden(), visit);
}

// Those of names that listing has. The views are of names.
template <class Names>
std::unordered_set<std::string_view> listed_among(const Listing& listing, const Names& names) {
    const std::unordered_set<std::string_view> wanted(names.begin(), names.end());
    std::unordered_set<std::string_view> listed;
    visit_all(listing, [&](const Entry& entry) {
        if (const auto it = wanted.find(entry.name); it != wanted.end()) {
            listed.insert(*it);
        }
    });
    return listed;
}

// True when a watch error still allows reading the directory (no live updates, or no error).
bool can_read_after_watch(std::error_code error) noexcept {
    return !error || error == std::errc::no_space_on_device ||
           error == std::errc::too_many_files_open;
}

// Shared state for a watched directory read, preloaded before open() or started directly inside it.
struct EarlyRead {
    core::WorkerPool::Handle pool;
    std::filesystem::path path;
    ReadOptions options;
    SortOrder order;
    core::CancelToken token;
    DirectoryWatcher::WatchId watch{0};

    // Loop-thread-only state.
    bool adopted{false};
    bool watch_done{false};
    std::error_code watch_error;
    std::vector<DirectoryEvent> events;
    std::vector<std::vector<Entry>> buffered;
    bool read_done{false};
    ReadResult read_result;
    std::function<void(std::vector<Entry>, const SortOrder&)> on_chunk;
    std::function<void(const ReadResult&)> on_done;
};

// Ensures SortOrder carries the MimeDatabase pointer used by Listing::add's same_order check.
SortOrder with_mime(SortOrder order, const std::shared_ptr<const MimeDatabase>& mime) noexcept {
    if (order.mime == nullptr && mime) {
        order.mime = mime.get();
    }
    return order;
}

std::shared_ptr<EarlyRead> start_watch_and_read(core::WorkerPool& pool, DirectoryWatcher& watcher,
                                                const std::filesystem::path& path,
                                                ReadOptions options, SortOrder order) {
    order = with_mime(order, options.mime);
    options.sort_order = order;
    auto early = std::make_shared<EarlyRead>();
    early->pool = pool.handle();
    early->path = path;
    early->options = std::move(options);
    early->order = order;

    auto after_add = [early](std::error_code error) {
        if (early->token.cancelled() || !can_read_after_watch(error)) {
            return;
        }
        static_cast<void>(load_directory(
            early->pool, early->token, early->path,
            [early](std::vector<Entry> batch) {
                if (batch.empty()) {
                    return;
                }
                if (early->adopted && early->on_chunk) {
                    early->on_chunk(std::move(batch), early->order);
                } else {
                    early->buffered.push_back(std::move(batch));
                }
            },
            [early](const ReadResult& result) {
                if (early->adopted && early->on_done) {
                    early->on_done(result);
                } else {
                    early->read_result = result;
                    early->read_done = true;
                }
            },
            early->options));
    };

    early->watch = watcher.watch(
        path,
        [early](const std::vector<DirectoryEvent>& events) {
            early->events.insert(early->events.end(), events.begin(), events.end());
        },
        [early](std::error_code error) {
            early->watch_done = true;
            early->watch_error = error;
        },
        std::move(after_add));
    return early;
}

}  // namespace

DirectoryModel::DirectoryModel(core::EventLoop& loop, core::WorkerPool& pool,
                               DirectoryWatcher& watcher, std::shared_ptr<const MimeDatabase> mime,
                               std::chrono::milliseconds settle)
    : loop_{loop},
      pool_{pool},
      watcher_{watcher},
      watcher_alive_{watcher.alive()},
      settle_{settle},
      listing_{SortOrder{.mime = mime.get()}} {
    options_.mime = std::move(mime);
}

DirectoryModel::~DirectoryModel() { stop(); }

void DirectoryModel::preload(core::WorkerPool& pool, DirectoryWatcher& watcher,
                             std::filesystem::path path, ReadOptions options, SortOrder order) {
    std::shared_ptr<EarlyRead> early =
        start_watch_and_read(pool, watcher, path, std::move(options), order);
    watcher.set_preload({.path = std::move(path),
                         .state = early,
                         .cancel = [&watcher, alive = watcher.alive(), early] {
                             early->token.cancel();
                             if (*alive && early->watch != 0) {
                                 watcher.unwatch(early->watch);
                                 early->watch = 0;
                             }
                         }});
}

void DirectoryModel::open(std::filesystem::path path) {
    stop();
    path_ = std::move(path);
    search_ = search_place(path_);
    listing_.clear();
    error_.clear();
    phone_ = false;
    phone_root_ = false;
    gvfs_share_ = false;
    notify(reset_change());

    if (fs::is_trash(path_)) {
        trash_ = true;
        writable_ = false;
        loading_ = true;
        load_trash();
        return;
    }
    if (is_search()) {
        load_search();
        return;
    }
    std::shared_ptr<EarlyRead> early =
        std::static_pointer_cast<EarlyRead>(watcher_.take_preload(path_));
    if (!early) {
        early = start_watch_and_read(pool_, watcher_, path_, options_, listing_.order());
    }
    loading_ = true;
    watch_ = early->watch;
    load_ = early->token;
    early->adopted = true;
    watcher_.rebind(
        watch_, [this](const std::vector<DirectoryEvent>& events) { on_events(events); },
        [this](std::error_code error) { watched(error); });
    if (early->watch_done) {
        watched(early->watch_error);
        if (early->token.cancelled() || !can_read_after_watch(early->watch_error)) {
            return;
        }
    }
    early->on_chunk = [this](std::vector<Entry> chunk, const SortOrder& order) {
        add_chunk(std::move(chunk), &order);
    };
    early->on_done = [this](const ReadResult& result) { finish_load(result); };
    if (!early->events.empty()) {
        std::vector<DirectoryEvent> events = std::move(early->events);
        early->events.clear();
        on_events(events);
        if (early->token.cancelled()) {
            return;
        }
    }
    for (std::vector<Entry>& ready : early->buffered) {
        add_chunk(std::move(ready), &early->order);
        if (early->token.cancelled()) {
            return;
        }
    }
    early->buffered.clear();
    if (early->read_done) {
        finish_load(early->read_result);
    }
}

void DirectoryModel::watched(std::error_code error) {
    if (!error) {
        watching_ = true;
        return;
    }
    if (error == std::errc::not_a_directory) {
        load_archive();  // a file, or a path through one: an archive's folder, or an error
        return;
    }
    if (error == std::errc::no_space_on_device) {
        // The per-user inotify watch limit: show the directory anyway, without live updates.
        log::warn("{}: cannot watch for changes (inotify watch limit reached)", path_.string());
    } else if (error == std::errc::too_many_files_open) {
        // No inotify instance at all (said once by the watcher): shown without live updates.
    } else if (error) {
        fail(error);
    }
}

void DirectoryModel::set_order(SortOrder order) {
    listing_.set_order(with_mime(order, options_.mime));
    notify(reset_change());
}

void DirectoryModel::set_filter(bool show_hidden, std::string keep) {
    const bool more = show_hidden && !listing_.shows_hidden();
    moved(listing_.set_filter(show_hidden, std::move(keep)));
    if (more && is_search()) {
        reload();  // hidden files were not looked for
    }
}

void DirectoryModel::set_only(Listing::Only only) { moved(listing_.set_only(std::move(only))); }

void DirectoryModel::hold(std::string name) { moved(listing_.hold(std::move(name))); }

void DirectoryModel::moved(Listing::Moved moved) {
    if (moved.hidden.empty() && moved.shown.empty()) {
        return;
    }
    ModelChange change;
    change.removed = std::move(moved.hidden);
    change.added = std::move(moved.shown);
    notify(change);
}

void DirectoryModel::start_load() {
    loading_ = true;
    ReadOptions load_options = options_;
    const SortOrder order = listing_.order();
    load_options.sort_order = order;
    load_ = load_directory(
        pool_, path_,
        [this, order](std::vector<Entry> chunk) { add_chunk(std::move(chunk), &order); },
        [this](const ReadResult& result) { finish_load(result); }, std::move(load_options));
}

void DirectoryModel::finish_load(const ReadResult& result) {
    loading_ = false;
    if (result.error) {
        fail_with(result.error, result.problem);
        return;
    }
    writable_ = result.writable;
    phone_ = result.phone;
    phone_root_ = result.phone_root;
    gvfs_share_ = result.gvfs_share;
    if (result.cut_short) {
        problem_ = core::tr("the server stopped responding, some files may be missing");
    }
    loaded();
}

void DirectoryModel::add_chunk(std::vector<Entry> chunk, const SortOrder* sorted_by) {
    ModelChange change;
    change.added.reserve(chunk.size());
    for (const Entry& entry : chunk) {
        change.added.push_back(entry.name);
    }
    listing_.add(std::move(chunk), sorted_by);
    notify(change);
}

void DirectoryModel::loaded() {
    notify(loaded_change());
    if (!dirty_.empty() || check_writable_) {
        schedule_refresh();  // changes that happened while loading
    }
}

SearchOptions DirectoryModel::search_options() const {
    return {.mime = options_.mime, .fstab = options_.fstab, .hidden = listing_.shows_hidden()};
}

void DirectoryModel::when_root_answers(std::function<void()> then) {
    refresh_job_ = watcher_.probe(
        search_.root,
        [root = search_.root,
         mount_table = options_.mount_table](const core::CancelToken& /*token*/) {
            struct stat info{};
            static_cast<void>(::stat(root.c_str(), &info));
            return is_gvfs_share_path(read_proc_file(mount_table), root);
        },
        [this, then = std::move(then)](bool gvfs_share) {
            gvfs_share_ = gvfs_share;
            then();
        });
}

void DirectoryModel::load_search() {
    loading_ = true;
    writable_ = false;
    when_root_answers([this] { start_search(); });
}

void DirectoryModel::start_search() {
    load_ = pool_.submit_streaming(
        core::Priority::visible,
        [place = search_, options = search_options()](const core::CancelToken& token, auto emit) {
            return search_folder(place, options, token,
                                 [&emit](std::vector<Entry> found) { emit(std::move(found)); });
        },
        [this](std::vector<Entry> found) { add_chunk(std::move(found)); },
        [this](const SearchResult& result) {
            loading_ = false;
            if (result.error) {
                fail_with(result.error, result.problem);
                return;
            }
            set_truncated(result.truncated);
            loaded();
        });
}

void DirectoryModel::reload() {
    if (trash_ && !loading_ && !error_) {
        // Read again with the list kept: apply_trash() needs it to tell which item is which.
        if (refresh_running_) {
            trash_again_ = true;
        } else {
            load_trash();
        }
        return;
    }
    if (!is_search()) {
        if (!path_.empty()) {
            open(std::filesystem::path{path_});
        }
        return;
    }
    if (loading_ || error_) {
        open(std::filesystem::path{path_});
        return;
    }

    stop();
    writable_ = false;
    refresh_running_ = true;
    when_root_answers([this] { search_whole(); });
}

void DirectoryModel::search_whole() {
    struct Found {
        SearchResult result;
        std::vector<Entry> entries;
    };

    refresh_job_ = pool_.submit(
        core::Priority::visible,
        [place = search_, options = search_options()](const core::CancelToken& token) {
            Found found;
            found.result =
                search_folder(place, options, token, [&found](std::vector<Entry> entries) {
                    found.entries.insert(found.entries.end(),
                                         std::make_move_iterator(entries.begin()),
                                         std::make_move_iterator(entries.end()));
                });
            return found;
        },
        [this](Found found) {
            refresh_running_ = false;
            if (found.result.error) {
                fail_with(found.result.error, found.result.problem);
                return;
            }
            set_truncated(found.result.truncated);
            notify(replace_all(std::move(found.entries), nullptr));
            if (!dirty_.empty()) {
                schedule_refresh();
            }
        });
}

void DirectoryModel::recheck(const std::vector<std::filesystem::path>& changed,
                             const std::vector<PlacedItem>& renamed) {
    if (!is_search() || error_) {
        return;
    }
    std::string below = search_.root.string();
    if (!below.ends_with('/')) {
        below += '/';
    }
    for (const std::filesystem::path& path : changed) {
        const std::string& text = path.native();
        if (text.empty()) {
            continue;
        }
        if (text.size() > below.size() && text.starts_with(below)) {
            dirty_.insert(text.substr(below.size()));
        } else if (below.starts_with(text + '/')) {
            reload();  // the searched folder itself
            return;
        }
    }
    // All at once: in "a" to "b", "b" to "c" nothing goes from "a" to "c".
    std::vector<std::pair<std::string, std::string>> origins;
    for (const PlacedItem& item : renamed) {
        if (item.from.native().starts_with(below) && item.to.native().starts_with(below)) {
            const std::string from = item.from.native().substr(below.size());
            const auto before = renames_.find(from);
            origins.emplace_back(item.to.native().substr(below.size()),
                                 before == renames_.end() ? from : before->second);
        }
    }
    for (const PlacedItem& item : renamed) {
        if (item.from.native().starts_with(below)) {
            renames_.erase(item.from.native().substr(below.size()));
        }
    }
    for (auto& [to, origin] : origins) {
        if (origin != to) {
            renames_[to] = std::move(origin);
        }
    }
    if (!dirty_.empty() && !loading_) {
        schedule_refresh();
    }
}

void DirectoryModel::refresh_search() {
    refresh_running_ = true;
    when_root_answers([this] { search_changed(); });
}

void DirectoryModel::search_changed() {
    struct Found {
        ChangedPaths changed;
        FoundAgain again;
    };

    std::vector<std::string> changed(dirty_.begin(), dirty_.end());
    dirty_.clear();
    std::vector<std::pair<std::string, std::string>> renames;
    for (const auto& [to, from] : renames_) {
        renames.emplace_back(from, to);
    }
    renames_.clear();
    refresh_job_ = pool_.submit(
        core::Priority::visible,
        [place = search_, changed = std::move(changed),
         options = search_options()](const core::CancelToken& token) {
            ChangedPaths paths{changed};
            FoundAgain again = search_again(place, paths, options, token);
            return Found{.changed = std::move(paths), .again = std::move(again)};
        },
        [this, renames = std::move(renames)](Found found) {
            refresh_running_ = false;
            if (found.again.truncated) {
                reload();  // which ones are the nearest takes the whole search
                return;
            }
            std::vector<std::string> names;
            std::vector<std::optional<Entry>> entries;
            std::unordered_set<std::string> seen;
            for (const Entry& entry : found.again.entries) {
                seen.insert(entry.name);
            }
            visit_all(listing_, [&](const Entry& entry) {
                if (!seen.contains(entry.name) && found.changed.covers(entry.name)) {
                    names.push_back(entry.name);
                    entries.emplace_back(std::nullopt);
                }
            });
            const std::unordered_set<std::string_view> before = listed_among(listing_, seen);
            std::size_t listed =
                listing_.entries().size() + listing_.hidden().size() - names.size();
            for (Entry& entry : found.again.entries) {
                if (!before.contains(entry.name)) {
                    if (listed == kMaxSearchResults) {
                        set_truncated(true);
                        continue;
                    }
                    ++listed;
                }
                names.push_back(entry.name);
                entries.emplace_back(std::move(entry));
            }
            apply(names, std::move(entries), renames);
            if (!dirty_.empty()) {
                schedule_refresh();
            }
        });
}

void DirectoryModel::set_truncated(bool truncated) {
    problem_ = truncated ? std::string{core::tr("more files match, the nearest are shown")}
                         : std::string{};
}

void DirectoryModel::stop() {
    load_.cancel();
    refresh_job_.cancel();
    refresh_running_ = false;
    loop_.remove(settle_timer_);
    settle_timer_ = 0;
    if (*watcher_alive_) {
        watcher_.unwatch(watch_);
    }
    watch_ = 0;
    loading_ = false;
    watching_ = false;
    writable_ = true;
    check_writable_ = false;
    dirty_.clear();
    moved_from_.clear();
    renames_.clear();
    moved_away_.clear();
    if (*watcher_alive_) {
        for (const auto& [dir, id] : trash_watches_) {
            watcher_.unwatch(id);
        }
    }
    trash_watches_.clear();
    trashed_.clear();
    trash_ = false;
    trash_again_ = false;
    archive_tree_.reset();
    archive_at_ = {};
    problem_.clear();
}

std::string DirectoryModel::problem() const {
    if (!problem_.empty()) {
        return problem_;
    }
    return error_ ? error_.message() : std::string{};
}

const archive::Entry* DirectoryModel::archive_entry(const std::string& name) const {
    if (!archive_tree_) {
        return nullptr;
    }
    return archive_tree_->entry(archive_at_.inner.empty() ? name : archive_at_.inner + "/" + name);
}

void DirectoryModel::load_archive() {
    struct Found {
        std::optional<ArchiveLocation> where;
        std::shared_ptr<const ArchiveTree> tree;
        std::vector<Entry> entries;  // the folder's, with their sort keys
    };

    loading_ = true;
    writable_ = false;
    refresh_running_ = true;
    refresh_job_ = pool_.submit(
        core::Priority::visible,
        [path = path_, mime = options_.mime](const core::CancelToken& token) {
            Found found;
            found.where = find_archive(path);
            if (found.where) {
                found.tree = archive_tree(found.where->archive, mime.get(),
                                          [&token] { return token.cancelled(); });
                if (const std::vector<Entry>* entries = found.tree->folder(found.where->inner)) {
                    found.entries = *entries;
                    for (Entry& entry : found.entries) {
                        entry.sort_key = make_sort_key(entry.name);
                    }
                }
            }
            return found;
        },
        [this](Found found) {
            refresh_running_ = false;
            loading_ = false;
            if (!found.where || !found.tree) {
                fail(std::make_error_code(std::errc::not_a_directory));
                return;
            }
            const ArchiveTree& tree = *found.tree;
            const std::vector<Entry>* entries = tree.folder(found.where->inner);
            const bool failed = tree.failure() != archive::Failure::none;
            if (entries == nullptr || (failed && entries->empty())) {
                fail_with(std::make_error_code(std::errc::io_error),
                          failed ? std::string{core::tr(tree.detail().c_str())}
                                 : std::string{core::tr("no such folder in the archive")});
                return;
            }
            archive_tree_ = std::move(found.tree);
            archive_at_ = std::move(*found.where);
            if (failed) {
                problem_ = core::trf("damaged: {}", core::tr(archive_tree_->detail().c_str()));
            } else if (const std::size_t out = archive_tree_->left_out(); out > 0) {
                problem_ = core::trnf("{} entry with unsafe names left out",
                                      "{} entries with unsafe names left out", out, out);
            }
            ModelChange change;
            change.added.reserve(entries->size());
            for (const Entry& entry : *entries) {
                change.added.push_back(entry.name);
            }
            listing_.add(std::move(found.entries));
            notify(change);
            notify(loaded_change());
        });
}

const TrashedItem* DirectoryModel::trashed(const std::string& name) const {
    const auto it = trashed_.find(name);
    return it == trashed_.end() ? nullptr : &it->second;
}

struct DirectoryModel::TrashListing {
    std::vector<TrashedItem> items;
    std::vector<Entry> entries;  // items[i]'s, named as listed
    std::vector<std::filesystem::path> info_dirs;
};

void DirectoryModel::load_trash() {
    refresh_running_ = true;
    refresh_job_ = pool_.submit(
        core::Priority::visible,
        [sources = trash_sources(), options = options_](const core::CancelToken& /*token*/) {
            // The home trash is made when missing (the specification asks for it), so it can be
            // watched from the start.
            if (!sources.home.empty()) {
                std::error_code ignored;
                std::filesystem::create_directories(sources.home / "files", ignored);
                std::filesystem::create_directories(sources.home / "info", ignored);
            }
            TrashListing listing;
            for (const TrashDir& trash : existing_trashes(sources)) {
                listing.info_dirs.push_back(trash.path / "info");
            }
            std::vector<TrashedItem> items = list_trash(sources);
            for (TrashedItem& item : items) {
                std::vector<std::optional<Entry>> read =
                    read_entries(item.path.parent_path(), {item.path.filename().string()},
                                 {.mime = options.mime, .sort_keys = false});
                if (read.empty() || !read.front()) {
                    continue;  // gone meanwhile
                }
                Entry entry = std::move(*read.front());
                entry.name = item.name;
                entry.sort_key = make_sort_key(entry.name);
                listing.entries.push_back(std::move(entry));
                listing.items.push_back(std::move(item));
            }
            return listing;
        },
        [this](TrashListing listing) {
            refresh_running_ = false;
            apply_trash(std::move(listing));
            if (std::exchange(trash_again_, false)) {
                load_trash();
            }
        });
}

namespace {

using TrashedItems = std::unordered_map<std::string, TrashedItem>;  // by name, as listed

// A place in files/ is used again once its item is gone, hence the date.
bool same_item(const TrashedItem& a, const TrashedItem& b) {
    return a.path == b.path && a.info.deleted == b.info.deleted;
}

// Items of one original name are numbered anew at every reading. An item listed under another
// name now is a rename, and a name that is another item's now lost its own.
void follow_items(const TrashedItems& before, const TrashedItems& now, ModelChange& change) {
    std::unordered_map<std::string_view, const std::string*> names;  // by the place in files/
    names.reserve(now.size());
    for (const auto& [name, item] : now) {
        names.emplace(item.path.native(), &name);
    }
    std::unordered_set<std::string_view> from;
    std::unordered_set<std::string_view> to;
    for (const auto& [name, item] : before) {
        const auto at = names.find(item.path.native());
        if (at != names.end() && same_item(item, now.at(*at->second))) {
            if (*at->second != name) {
                change.renamed.emplace_back(name, *at->second);
                from.insert(name);
                to.insert(*at->second);
            }
        } else if (now.contains(name)) {
            change.removed.push_back(name);
        }
    }
    std::erase_if(change.removed, [&from](const std::string& name) { return from.contains(name); });
    std::erase_if(change.added, [&to](const std::string& name) { return to.contains(name); });
}

}  // namespace

void DirectoryModel::apply_trash(TrashListing listing) {
    // Watch the info/ folders: an item comes or goes with its .trashinfo.
    std::unordered_map<std::string, DirectoryWatcher::WatchId> watches;
    for (const std::filesystem::path& dir : listing.info_dirs) {
        const std::string key = dir.string();
        if (const auto it = trash_watches_.find(key); it != trash_watches_.end()) {
            watches.emplace(key, it->second);
            trash_watches_.erase(it);
            continue;
        }
        const auto changed = [this] {
            if (refresh_running_) {
                trash_again_ = true;
                return;
            }
            if (settle_timer_ == 0) {
                settle_timer_ = loop_.add_timer(settle_, std::chrono::milliseconds{0}, [this] {
                    settle_timer_ = 0;
                    load_trash();
                });
            }
        };
        const DirectoryWatcher::WatchId id = watcher_.watch(
            dir, [changed](const std::vector<DirectoryEvent>& /*events*/) { changed(); },
            [this, key, changed](std::error_code error) {
                if (error) {
                    trash_watches_.erase(key);  // tried again at the next listing
                } else {
                    changed();  // what came before the watch was in place
                }
            });
        watches.emplace(key, id);
    }
    for (const auto& [dir, id] : trash_watches_) {
        watcher_.unwatch(id);  // a trash that went away (a disk unmounted)
    }
    trash_watches_ = std::move(watches);

    std::unordered_map<std::string, TrashedItem> items;
    for (std::size_t i = 0; i < listing.items.size(); ++i) {
        items.emplace(listing.entries[i].name, std::move(listing.items[i]));
    }
    ModelChange change =
        replace_all(std::move(listing.entries), [this, &items](const std::string& name) {
            const TrashedItem* const was = trashed(name);
            return was == nullptr || !same_item(*was, items.at(name));
        });
    follow_items(trashed_, items, change);
    trashed_ = std::move(items);
    const bool first = loading_;
    loading_ = false;
    if (!change.added.empty() || !change.removed.empty() || !change.updated.empty() ||
        !change.renamed.empty()) {
        notify(change);
    }
    if (first) {
        notify(loaded_change());
    }
}

ModelChange DirectoryModel::replace_all(
    std::vector<Entry> entries, const std::function<bool(const std::string& name)>& changed) {
    struct Before {
        const Entry* entry;
        bool present{false};
    };

    std::unordered_map<std::string_view, Before> listed;
    listed.reserve(listing_.entries().size() + listing_.hidden().size());
    visit_all(listing_, [&listed](const Entry& entry) {
        listed.emplace(entry.name, Before{.entry = &entry});
    });
    ModelChange change;
    std::vector<Entry> present;
    for (Entry& entry : entries) {
        const auto before = listed.find(entry.name);
        if (before == listed.end()) {
            change.added.push_back(entry.name);
            present.push_back(std::move(entry));
            continue;
        }
        before->second.present = true;
        const Entry& was = *before->second.entry;
        if ((changed && changed(entry.name)) || was.size != entry.size ||
            was.modified_ns != entry.modified_ns || was.kind != entry.kind ||
            was.mode != entry.mode) {
            change.updated.push_back(entry.name);
            present.push_back(std::move(entry));
        }
    }
    std::unordered_set<std::string> gone;
    for (const auto& [name, before] : listed) {
        if (!before.present) {
            gone.emplace(name);
            change.removed.emplace_back(name);
        }
    }
    listing_.replace(gone, std::move(present));
    return change;
}

void DirectoryModel::on_events(const std::vector<DirectoryEvent>& events) {
    using Kind = DirectoryEvent::Kind;
    for (const DirectoryEvent& event : events) {
        switch (event.kind) {
            case Kind::directory_gone:
                fail(std::make_error_code(std::errc::no_such_file_or_directory));
                return;
            case Kind::overflow:
                // Events were lost: read the whole directory again.
                load_.cancel();
                refresh_job_.cancel();
                refresh_running_ = false;
                loop_.remove(settle_timer_);
                settle_timer_ = 0;
                dirty_.clear();
                check_writable_ = false;
                moved_from_.clear();
                renames_.clear();
                moved_away_.clear();
                listing_.clear();
                notify(reset_change());
                start_load();
                return;
            case Kind::moved_from:
                moved_from_[event.cookie] = event.name;
                moved_away_.insert(event.name);
                dirty_.insert(event.name);
                break;
            case Kind::moved_to:
            case Kind::created:
            case Kind::deleted: {
                // Another file there now, or none: a rename to this name goes no further.
                renames_.erase(event.name);
                moved_away_.erase(event.name);
                const auto from = moved_from_.find(event.cookie);
                if (event.kind == Kind::moved_to && from != moved_from_.end()) {
                    add_rename(from->second, event.name);
                    moved_from_.erase(from);
                }
                dirty_.insert(event.name);
                break;
            }
            case Kind::changed:
                if (event.name.empty()) {
                    check_writable_ = true;  // the directory's own attributes changed (chmod)
                } else {
                    dirty_.insert(event.name);
                }
                break;
        }
    }
    if (!loading_) {
        schedule_refresh();
    }
}

void DirectoryModel::add_rename(const std::string& from, const std::string& to) {
    // A file renamed again from where a rename put it: one rename (a change of case through a
    // hidden name). Back to where it came from (a swap): none.
    const auto before = renames_.find(from);
    if (before == renames_.end()) {
        renames_[to] = from;
        return;
    }
    std::string origin = std::move(before->second);
    renames_.erase(before);
    if (origin != to) {
        renames_[to] = std::move(origin);
    }
}

void DirectoryModel::schedule_refresh() {
    if (settle_timer_ != 0 || refresh_running_) {
        return;  // already coming; a running refresh reschedules when it lands
    }
    settle_timer_ = loop_.add_timer(settle_, std::chrono::milliseconds{0}, [this] {
        settle_timer_ = 0;
        refresh();
    });
}

void DirectoryModel::refresh() {
    if (is_search()) {
        refresh_search();
        return;
    }
    if (dirty_.empty() && !check_writable_) {
        return;
    }
    const bool check_writable = std::exchange(check_writable_, false);
    std::vector<std::string> names(dirty_.begin(), dirty_.end());
    std::vector<std::pair<std::string, std::string>> renames;
    renames.reserve(renames_.size());
    for (auto& [to, from] : renames_) {
        renames.emplace_back(std::move(from), to);
    }
    std::unordered_set<std::string> moved_away = std::move(moved_away_);
    dirty_.clear();
    renames_.clear();
    moved_away_.clear();
    moved_from_.clear();  // a move away whose pair never came: just a removal
    refresh_running_ = true;

    struct Refreshed {
        std::vector<std::optional<Entry>> entries;
        std::optional<bool> writable;
    };

    refresh_job_ = pool_.submit(
        core::Priority::visible,
        [path = path_, names, moved_away = std::move(moved_away), options = options_,
         check_writable](const core::CancelToken& /*token*/) {
            Refreshed refreshed;
            if (!names.empty()) {
                refreshed.entries = read_entries(path, names, options);
                drop_unlisted(path, names, moved_away, refreshed.entries);
            }
            if (check_writable) {
                refreshed.writable = faccessat(AT_FDCWD, path.c_str(), W_OK, AT_EACCESS) == 0 &&
                                     !is_phone_path(read_proc_file(options.mount_table), path);
            }
            return refreshed;
        },
        [this, names, renames = std::move(renames)](Refreshed refreshed) {
            refresh_running_ = false;
            if (refreshed.writable) {
                writable_ = *refreshed.writable;
            }
            if (!names.empty()) {
                apply(names, std::move(refreshed.entries), renames);
            }
            if (!dirty_.empty() || check_writable_) {
                schedule_refresh();
            }
        });
}

void DirectoryModel::apply(const std::vector<std::string>& names,
                           std::vector<std::optional<Entry>> entries,
                           const std::vector<std::pair<std::string, std::string>>& renames) {
    ModelChange change;
    const std::unordered_set<std::string_view> listed = listed_among(listing_, names);
    std::unordered_set<std::string> gone;
    std::vector<Entry> present;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const std::string& name = names[i];
        if (std::optional<Entry>& entry = entries[i]; entry.has_value()) {
            (listed.contains(name) ? change.updated : change.added).push_back(name);
            present.push_back(std::move(entry.value()));
        } else if (listed.contains(name)) {
            change.removed.push_back(name);
            gone.insert(name);
        }
    }
    std::unordered_set<std::string_view> kept;
    if (is_search() && !renames.empty()) {
        kept.insert(change.updated.begin(), change.updated.end());
    }
    // A rename is a removal of the old name and an addition of the new one in the same batch.
    if (!renames.empty()) {
        std::unordered_set<std::string_view> removed(change.removed.begin(), change.removed.end());
        std::unordered_set<std::string_view> added(change.added.begin(), change.added.end());
        std::unordered_set<std::string_view> drop_removed;
        std::unordered_set<std::string_view> drop_added;
        for (const auto& [from, to] : renames) {
            const bool has_removed = removed.contains(from);
            const bool has_added = added.contains(to);
            if (is_search()) {
                // Nordend's own, so also those to or from a name another file has (a chain, a
                // swap).
                const bool was = has_removed || kept.contains(from);
                const bool is = has_added || kept.contains(to);
                if (was && is) {
                    if (has_removed) {
                        removed.erase(from);
                        drop_removed.insert(from);
                    }
                    if (has_added) {
                        added.erase(to);
                        drop_added.insert(to);
                    }
                    change.renamed.emplace_back(from, to);
                }
                continue;
            }
            if (has_removed && has_added) {
                removed.erase(from);
                added.erase(to);
                drop_removed.insert(from);
                drop_added.insert(to);
                change.renamed.emplace_back(from, to);
            }
        }
        if (!drop_removed.empty()) {
            std::erase_if(change.removed,
                          [&](const std::string& name) { return drop_removed.contains(name); });
        }
        if (!drop_added.empty()) {
            std::erase_if(change.added,
                          [&](const std::string& name) { return drop_added.contains(name); });
        }
    }
    if (is_search() && !gone.empty()) {
        const std::vector<Entry>& shown = listing_.entries();
        const auto first = std::ranges::find_if(
            shown, [&gone](const Entry& entry) { return gone.contains(entry.name); });
        change.gap = static_cast<std::size_t>(first - shown.begin());
    }
    listing_.replace(gone, std::move(present));
    if (!change.added.empty() || !change.removed.empty() || !change.updated.empty() ||
        !change.renamed.empty()) {
        notify(change);
    }
}

void DirectoryModel::notify(const ModelChange& change) {
    ++revision_;
    if (change_handler_) {
        change_handler_(change);
    }
}

void DirectoryModel::mark_disconnected(std::string problem) {
    fail_with(std::make_error_code(std::errc::not_connected), std::move(problem));
}

void DirectoryModel::fail(std::error_code error) { fail_with(error, {}); }

void DirectoryModel::fail_with(std::error_code error, std::string problem) {
    stop();
    error_ = error;
    problem_ = std::move(problem);
    listing_.clear();
    notify(reset_change());
}

}  // namespace nordend::fs
