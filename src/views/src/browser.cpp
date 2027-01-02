#include "nordend/views/browser.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/memory.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/compress.hpp"
#include "nordend/fs/erase.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/icon.hpp"
#include "nordend/fs/links.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/views/folder_tree.hpp"
#include "nordend/views/format.hpp"

namespace nordend::views {
namespace {

// A picture or text dropped into a folder where fstab mounts something that is not mounted: the
// refusal, before anything is written (on the worker, as it may wait on a share).
std::optional<fs::Saved> unmounted_drop(const std::filesystem::path& folder) {
    const std::optional<fs::FstabMount> missing = fs::missing_mount(fs::kFstab, folder);
    if (!missing) {
        return std::nullopt;
    }
    return fs::Saved{.name = {},
                     .problem = fs::SaveProblem::not_mounted,
                     .error = {},
                     .why = fs::unmounted_text(*missing)};
}

// Marks Nordend's drag or copy out of an archive: its paths are not on disk, and the text it
// carries is no content to save.
constexpr std::string_view kArchiveDrag = "application/x-nordend-archive-drag";

constexpr float kSplitGrab = 4.0F;
constexpr std::chrono::milliseconds kUnmountRetry{500};
constexpr float kMinSplitPaneWidth = 220.0F;
constexpr float kActivePaneBarHeight = 2.0F;

// A descriptor closed with its owner.
struct OwnedFd {
    int fd{-1};

    explicit OwnedFd(int owned) : fd{owned} {}

    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&&) = delete;
    OwnedFd& operator=(OwnedFd&&) = delete;

    ~OwnedFd() { close(fd); }
};

// paths grouped by the folder they are in, in the order met: one transfer for each folder.
std::vector<std::pair<std::filesystem::path, std::vector<std::string>>> by_folder(
    const std::vector<std::filesystem::path>& paths) {
    std::vector<std::pair<std::filesystem::path, std::vector<std::string>>> folders;
    std::map<std::filesystem::path, std::size_t> index;
    for (const std::filesystem::path& path : paths) {
        const std::filesystem::path parent = path.parent_path();
        const auto [it, added] = index.try_emplace(parent, folders.size());
        if (added) {
            folders.emplace_back(parent, std::vector<std::string>{});
        }
        folders[it->second].second.push_back(path.filename().string());
    }
    return folders;
}

// What a transfer says before its first byte: "Getting ready to extract…", "move" or "copy".
std::string getting_ready(bool extract, bool move) {
    if (extract) {
        return core::tr("Getting ready to extract…");
    }
    return move ? core::tr("Getting ready to move…") : core::tr("Getting ready to copy…");
}

// "Getting ready to copy 3 items…".
std::string getting_ready_for(bool extract, bool move, std::size_t items) {
    if (extract) {
        return core::trnf("Getting ready to extract {} item…", "Getting ready to extract {} items…",
                          items, items);
    }
    return move ? core::trnf("Getting ready to move {} item…", "Getting ready to move {} items…",
                             items, items)
                : core::trnf("Getting ready to copy {} item…", "Getting ready to copy {} items…",
                             items, items);
}

// "Copying 3 files · 1.2 MB of 4 MB".
std::string transfer_running(bool extract, bool move, std::size_t files, const std::string& done,
                             const std::string& total) {
    if (extract) {
        return core::trnf("Extracting {} file · {} of {}", "Extracting {} files · {} of {}", files,
                          files, done, total);
    }
    return move ? core::trnf("Moving {} file · {} of {}", "Moving {} files · {} of {}", files,
                             files, done, total)
                : core::trnf("Copying {} file · {} of {}", "Copying {} files · {} of {}", files,
                             files, done, total);
}

// "Copied 3 files".
std::string transferred(bool extract, bool move, std::size_t files) {
    if (extract) {
        return core::trnf("Extracted {} file", "Extracted {} files", files, files);
    }
    return move ? core::trnf("Moved {} file", "Moved {} files", files, files)
                : core::trnf("Copied {} file", "Copied {} files", files, files);
}

// Back and forward before the path, in Nordend's own header or in the path row (ROADMAP 3⅞).
constexpr float kNavigationSize = 26.0F;
constexpr float kNavigationGap = 8.0F;

std::filesystem::path home_directory() {
    const char* const home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe): at start
    return home != nullptr && *home == '/' ? std::filesystem::path{home} : std::filesystem::path{};
}

// Whether path is a folder on disk (restore_tabs(), reopen_tab(); the trash and archives have
// none). On the watcher's thread: a dead network share may hang it.
bool folder_there(const std::filesystem::path& path) {
    std::error_code error;
    return !path.empty() && std::filesystem::is_directory(path, error);
}

// Whether a step in the history leads nowhere now: nothing at its path. The trash and a folder in
// an archive are never gone here; opening them says what is wrong. On the watcher's thread.
bool step_gone(const std::filesystem::path& folder) {
    if (fs::is_trash(folder)) {
        return false;
    }
    const std::filesystem::path real =
        fs::is_search(folder) ? fs::search_place(folder).root : folder;
    struct stat info{};
    return ::stat(real.c_str(), &info) != 0 && errno == ENOENT;
}

// A transfer of more items has the open search results searched again as a whole.
constexpr std::size_t kMaxRechecked = 1'000;

// The trash and search results: no folder on disk for a session or a view of its own to keep.
bool is_virtual(const Folder& folder) { return folder.is_trash() || folder.is_search(); }

// Selects only the names currently listed in folder, leaving the selection untouched if none are.
void select_present(Folder& folder, const std::vector<std::string>& names,
                    Folder::PickClock::time_point started) {
    if (names.empty() || folder.picked_since(started)) {
        return;
    }
    std::unordered_set<std::string_view> wanted;
    wanted.reserve(names.size());
    for (const std::string& name : names) {
        wanted.insert(name);
    }
    std::vector<std::string> present;
    for (const fs::Entry& entry : folder.entries()) {
        if (wanted.contains(entry.name)) {
            present.push_back(entry.name);
        }
    }
    if (!present.empty()) {
        folder.select_arrived(present, started);
    }
}

}  // namespace

Browser::Browser(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
                 std::shared_ptr<const fs::MimeDatabase> mime, std::function<void()> redraw,
                 std::function<void(ui::CursorShape)> set_cursor,
                 std::shared_ptr<const thumbs::Cache> thumbnails)
    : loop_{loop},
      pool_{pool},
      idle_trim_{loop},
      redraw_{redraw},
      set_cursor_{std::move(set_cursor)},
      thumbnail_cache_{thumbnails},
      thumbnails_{thumbnails ? std::make_unique<Thumbnails>(pool, thumbnails, redraw) : nullptr},
      info_pane_{loop, pool, thumbnails_.get(), redraw},
      watcher_{watcher},
      mime_{mime},
      quick_look_{loop, pool, mime, std::move(thumbnails), redraw, thumbnails_.get()},
      sidebar_{redraw, resize_cursor(), [this](const fs::Place& place) { open_place(place); }},
      breadcrumb_{redraw,
                  [this](const std::filesystem::path& folder, const std::string& child) {
                      go_to(folder, child);
                  },
                  [this] { open_path_entry(PathEntry::Opening::at_end); }, home_directory()},
      path_entry_{
          redraw,
          [this](const std::filesystem::path& folder,
                 std::function<void(PathEntry::Listing)> done) {
              return list_for_entry(folder, std::move(done));
          },
          [this](const std::filesystem::path& path, const std::string& file) { go_to(path, file); },
          [this](const std::string& address) { return open_address(address); },
          [this](std::string problem) { show_message(std::move(problem), false); },
          home_directory()},
      tab_bar_{redraw,
               {.select = [this](std::size_t index) { select_tab(index); },
                .close = [this](std::size_t index) { close_tab(index); },
                .add = [this] { new_tab(); },
                .list = [this](float x, float y) { open_tab_list(x, y); }}},
      status_bar_{loop, pool, redraw,
                  [this](std::size_t view) { choose_mode(static_cast<Mode>(view)); },
                  [this] { shortcuts_.open(); }},
      pick_bar_{redraw,
                {.accept = [this] { accept_pick(); },
                 .cancel = [this] { cancel_pick(); },
                 .new_folder = [this] { new_folder(); },
                 .item = [this](std::size_t item, float x, float y) { pick_item(item, x, y); }}},
      shortcuts_{redraw},
      settings_{loop, redraw},
      editor_{redraw,
              [this](const std::shared_ptr<Folder>& folder, const std::string& from,
                     const std::string& to) { rename(folder, from, to); },
              [this](const std::shared_ptr<Folder>& folder, std::vector<std::string> names,
                     std::string name, std::string keep) {
                  rename_several(folder, names, std::move(name), std::move(keep));
              },
              [this](std::string problem) { show_message(std::move(problem), true); }},
      conflict_{redraw},
      confirm_{redraw},
      quit_confirm_{redraw},
      passphrase_{{.redraw = redraw,
                   .submit = [this](std::string_view passphrase) { unlock_disk(passphrase); },
                   .cancel = [this] { unlock_ = {}; }}},
      network_auth_{{.redraw = redraw,
                     .submit_password =
                         [this](const NetworkAuthCard::PasswordReply& reply) {
                             if (const auto answer = std::exchange(auth_.password, nullptr)) {
                                 answer(reply, false);
                             }
                         },
                     .submit_choice =
                         [this](std::size_t choice) {
                             if (const auto answer = std::exchange(auth_.choice, nullptr)) {
                                 answer(choice, false);
                             }
                         },
                     .cancel = [this] { cancel_network_connect(std::string{auth_.uri}); }}},
      rename_panel_{pool, redraw},
      disk_usage_panel_{
          loop,
          pool,
          redraw,
          {.open_folder =
               [this](const std::filesystem::path& folder, const std::string& select_name) {
                   if (select_name.empty()) {
                       open(folder);
                   } else {
                       go_to(folder, select_name);
                   }
               },
           .trash_item =
               [this](const std::filesystem::path& path) { trash_paths({path}, Purpose::user); },
           .copy_path =
               [this](const std::filesystem::path& path) {
                   copy_text(path.string(), core::trf("Copied path “{}”", path.string()));
               }}},
      operations_panel_{{.redraw = redraw,
                         .toggle_pause = [this] { toggle_pause_transfer(); },
                         .cancel = [this](fs::TransferId id) { cancel_transfer(id); },
                         .clear_recent =
                             [this] {
                                 recent_operations_.clear();
                                 sync_operations();
                             },
                         .retry = [this](std::uint64_t id) { retry_operation(id); }}},
      menu_{std::move(redraw)},
      palette_{redraw_},
      trash_model_{loop, pool, watcher, std::move(mime)},
      transfers_{loop,
                 [this](fs::TransferId id, const fs::TransferRequest& request,
                        const fs::TransferProgress& progress) {
                     transfer_progress(id, request, progress);
                 },
                 [this](const fs::Conflict& conflict, std::function<void(fs::Resolution)> answer) {
                     ask(conflict, std::move(answer));
                 },
                 [this](fs::TransferId id, const fs::TransferRequest& request,
                        const fs::TransferResult& result) { transfer_done(id, request, result); }} {
    add_pane(0);
    info_pane_.set_copy_sum_handler(
        [this](const std::string& sum) { copy_text(sum, core::tr("Copied the SHA-256 sum")); });
    quick_look_.set_close_handler([this, alive = alive_] {
        if (*alive) {
            idle_trim_.request();
        }
    });
    palette_.set_chosen_handler([this](const std::string& id) {
        std::erase(palette_recent_, id);
        palette_recent_.insert(palette_recent_.begin(), id);
        if (palette_recent_.size() > State::kMaxRecent) {
            palette_recent_.resize(State::kMaxRecent);
        }
    });
    palette_.set_close_handler([this] {
        palette_use_ = PaletteUse::commands;
        if (finder_) {
            finder_.reset();  // its paths go, and the memory they took back to the system
            core::give_back_free_memory();
        }
    });
    sidebar_.set_eject_handler([this](const fs::Place& place) {
        if (place.section == fs::Place::Section::network || place.is_gvfs_device()) {
            unmount_network_place(place);
        } else {
            eject_place(place);
        }
    });
    sidebar_.set_cancel_connect_handler([this](const fs::Place& place) {
        if (!place.network.uri.empty()) {
            cancel_network_connect(place.network.uri);
        }
    });
    status_bar_.set_cancel_handler([this] { cancel_transfer(); });
    status_bar_.set_pause_handler([this] { toggle_pause_transfer(); });
    status_bar_.set_operations_handler([this] { open_operations(); });
    status_bar_.set_split_handler([this] { toggle_split(); });
    sidebar_.set_menu_handler(
        [this](const fs::Place& place, float x, float y) { place_menu(place, x, y); });
    sidebar_.set_rename_handler(
        [this](const std::filesystem::path& folder, const std::string& label) {
            rename_bookmark(folder, label);
        });
    sidebar_.set_rename_network_handler([this](const std::string& uri, const std::string& label) {
        rename_network_bookmark(uri, label);
    });
    sidebar_.set_move_handler(
        [this](const fs::Place& place, int step) { move_place(place, step); });
    home_trash_ = fs::home_trash();
    trash_model_.set_change_handler([this](const fs::ModelChange& /*change*/) {
        const bool full = !trash_model_.listing().entries().empty();
        if (full != trash_full_) {
            trash_full_ = full;
            show_places();
        }
    });
    trash_model_.open(fs::trash_path());
}

std::size_t Browser::tab_count() const noexcept { return tabs_.size(); }

bool Browser::is_split() const noexcept { return tabs_.at(active_).secondary != nullptr; }

bool Browser::secondary_active() const noexcept {
    return tabs_.at(active_).secondary != nullptr && tabs_.at(active_).secondary_active;
}

float Browser::split_fraction() const noexcept { return tabs_.at(active_).split_fraction; }

Pane* Browser::inactive_pane() noexcept {
    const Tab& tab = tabs_.at(active_);
    if (!tab.secondary) {
        return nullptr;
    }
    return tab.secondary_active ? tab.primary.get() : tab.secondary.get();
}

const Pane* Browser::inactive_pane() const noexcept {
    const Tab& tab = tabs_.at(active_);
    if (!tab.secondary) {
        return nullptr;
    }
    return tab.secondary_active ? tab.primary.get() : tab.secondary.get();
}

Pane& Browser::pane() noexcept {
    Tab& tab = tabs_.at(active_);
    return tab.secondary_active && tab.secondary ? *tab.secondary : *tab.primary;
}

const Pane& Browser::pane() const noexcept {
    const Tab& tab = tabs_.at(active_);
    return tab.secondary_active && tab.secondary ? *tab.secondary : *tab.primary;
}

template <typename Fn>
void Browser::for_each_pane(const Fn& fn) {
    for (Tab& tab : tabs_) {
        fn(*tab.primary);
        if (tab.secondary) {
            fn(*tab.secondary);
        }
    }
    for (const LeftPane& left : hover_.left) {
        if (left.pane) {
            fn(*left.pane);
        }
    }
}

void Browser::sync_pane_info(Tab& tab) noexcept {
    if (tab.secondary) {
        tab.primary->set_info_pane(nullptr);
        tab.secondary->set_info_pane(nullptr);
    } else {
        tab.primary->set_info_pane(&info_pane_);
    }
}

void Browser::reset_split_drag() noexcept {
    if (pointer_target_ == Target::split_divider || pointer_target_ == Target::split_info) {
        pointer_target_ = Target::view;
    }
    split_divider_drag_ = false;
    split_divider_hover_ = false;
    split_info_drag_.reset();
    split_info_edge_hover_ = false;
}

std::unique_ptr<Pane> Browser::make_pane(const Pane* from) {
    auto created = std::make_unique<Pane>(loop_, pool_, watcher_, mime_, redraw_, resize_cursor(),
                                          thumbnails_.get(), &info_pane_);
    Pane& added = *created;
    added.serial = next_pane_++;
    const auto wire = [this](auto& view) {
        view.set_open_handler([this] { open_selection(); });
        view.set_edit_slot(&editor_.slot());
        view.set_menu_handler([this](float x, float y) { open_menu(x, y, false); });
        view.set_drop_mark(&drop_mark_);
        view.set_cut_marks(&cut_marks_);
        view.set_mount_table(place_sources_.mountinfo);
        view.set_folder_release_handler([this, alive = alive_](std::size_t entries) {
            if (*alive && entries >= kLargeFolderTrimThreshold) {
                idle_trim_.request();
            }
        });
        view.set_folder_load_handler([this, alive = alive_](const std::shared_ptr<Folder>& folder) {
            if (*alive && folder) {
                if (folder->entries().size() + folder->hidden_count() >=
                    kLargeFolderTrimThreshold) {
                    idle_trim_.request();  // the buffers the list grew through
                }
                on_folder_settled(folder);
            }
        });
    };
    wire(added.columns);
    wire(added.grid);
    wire(added.details);
    // A zoom is the pane's: its two lists take the size (the grid has its own).
    Pane* const zoomed = &added;
    const auto lists = [zoomed](std::size_t index) {
        zoomed->columns.set_list_size(index);
        zoomed->details.set_list_size(index);
    };
    added.columns.set_zoom_handler(lists);
    added.details.set_zoom_handler(lists);
    added.details.set_sort_handler(
        [this](const fs::SortOrder& order) { choose_sort(order.key, order.descending); });
    if (from != nullptr) {
        added.details.set_sort(from->details.order().key, from->details.order().descending);
        added.columns.set_order(added.details.order());
        added.grid.set_order(added.details.order());
        added.details.set_widths(from->details.widths());
        added.columns.set_list_size(from->details.list_size());
        added.details.set_list_size(from->details.list_size());
        added.grid.set_size_index(from->grid.size_index());
    }
    added.columns.set_show_hidden(show_hidden_);
    added.grid.set_show_hidden(show_hidden_);
    added.details.set_show_hidden(show_hidden_);
    added.columns.set_only(only_);
    added.grid.set_only(only_);
    added.details.set_only(only_);
    added.grid.set_info_visible(info_visible_);
    added.details.set_info_visible(info_visible_);
    added.details.set_alternate_rows(alternate_rows_);
    return created;
}

Pane& Browser::add_pane(std::size_t at) {
    at = std::min(at, tabs_.size());
    const Pane* const from = tabs_.empty() ? nullptr : &pane();
    const auto it = tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(at),
                                 Tab{.primary = make_pane(from)});
    return *it->primary;
}

void Browser::activate_pane(bool secondary) {
    Tab& tab = tabs_.at(active_);
    if (!tab.secondary || tab.secondary_active == secondary) {
        return;
    }
    path_entry_.close();
    stop_typing();
    note_location();
    leave_pane();
    tab.secondary_active = secondary;
    redraw_();
}

void Browser::activate_pane_at(float x, float y) {
    if (!is_split()) {
        return;
    }
    if (left_pane_area_.contains(x, y) && secondary_active()) {
        activate_pane(false);
    } else if (right_pane_area_.contains(x, y) && !secondary_active()) {
        activate_pane(true);
    }
}

void Browser::toggle_split() {
    if (pick_) {
        return;
    }
    sidebar_.set_focused(false);
    if (is_split()) {
        close_split();
        return;
    }
    const std::shared_ptr<Folder> shown = current_folder();
    const std::filesystem::path directory = shown ? shown->path() : home_directory();
    note_location();
    const Mode mode = pane().mode;
    const Mode chosen = pane().chosen;
    path_entry_.close();
    stop_typing();
    leave_pane();
    Tab& tab = tabs_.at(active_);
    tab.secondary = make_pane(tab.primary.get());
    tab.secondary_active = true;
    tab.split_by_option = false;
    tab.split_fraction = kDefaultSplitFraction;
    sync_pane_info(tab);
    pane().mode = mode;
    pane().chosen = chosen;
    pane().mode = mode_for(pane(), directory);
    open(directory);
    enter_pane();
}

void Browser::close_split() {
    if (!is_split()) {
        return;
    }
    close_split_pane(active_, tabs_.at(active_).secondary_active);
}

void Browser::close_split_pane(std::size_t index, bool keep_secondary) {
    if (index >= tabs_.size() || !tabs_.at(index).secondary) {
        return;
    }
    Tab& tab = tabs_.at(index);
    const bool shown = index == active_;
    const bool active_closing = shown && tab.secondary_active != keep_secondary;
    if (shown) {
        note_location();
        if (active_closing) {
            leave_pane();
        } else {
            quick_look_.close();
        }
        path_entry_.close();
        stop_typing();
    } else {
        note_location(keep_secondary ? *tab.secondary : *tab.primary);
    }
    if (keep_secondary) {
        tab.primary = std::move(tab.secondary);
    } else {
        tab.secondary.reset();
    }
    idle_trim_.request();
    tab.secondary_active = false;
    if (shown) {
        reset_split_drag();
    }
    sync_pane_info(tab);
    if (active_closing) {
        enter_pane();
    } else {
        redraw_();
    }
}

void Browser::switch_pane() {
    if (!is_split()) {
        return;
    }
    activate_pane(!tabs_.at(active_).secondary_active);
    enter_pane();
}

void Browser::swap_panes() {
    if (!is_split()) {
        return;
    }
    Tab& tab = tabs_.at(active_);
    std::swap(tab.primary, tab.secondary);
    tab.secondary_active = !tab.secondary_active;
    redraw_();
}

void Browser::open_same_in_other_pane() {
    if (!is_split()) {
        return;
    }
    const std::shared_ptr<Folder> shown = current_folder();
    if (!shown) {
        return;
    }
    open_in_other_pane(shown->path());
}

void Browser::add_second_pane(const std::filesystem::path& directory) {
    Tab& tab = tabs_.at(active_);
    const Mode mode = tab.primary->mode;
    const Mode chosen = tab.primary->chosen;
    tab.secondary = make_pane(tab.primary.get());
    tab.split_by_option = false;
    tab.split_fraction = kDefaultSplitFraction;
    sync_pane_info(tab);
    tab.secondary_active = true;
    pane().mode = mode;
    pane().chosen = chosen;
    pane().mode = mode_for(pane(), directory);
    open(directory);
    tab.secondary_active = false;
}

void Browser::split_new_tab(const std::filesystem::path& directory) {
    if (split_new_tabs_ && !pick_ && !is_split()) {
        add_second_pane(directory);
        tabs_.at(active_).split_by_option = true;
    }
}

void Browser::split_first_tab() {
    if (const std::shared_ptr<Folder> shown = current_folder()) {
        split_new_tab(shown->path());
    }
}

void Browser::open_in_other_pane(const std::filesystem::path& directory) {
    if (pick_ || directory.empty()) {
        return;
    }
    Tab& tab = tabs_.at(active_);
    note_location();
    const bool was_secondary = tab.secondary_active;
    if (!tab.secondary) {
        add_second_pane(directory);
    } else {
        tab.secondary_active = !was_secondary;
        open(directory);
        tab.secondary_active = was_secondary;
    }
    redraw_();
}

void Browser::set_split_fraction(float fraction) {
    Tab& tab = tabs_.at(active_);
    const float clamped = std::clamp(fraction, kMinSplitFraction, kMaxSplitFraction);
    if (clamped != tab.split_fraction) {
        tab.split_fraction = clamped;
        redraw_();
    }
}

void Browser::leave_pane() {
    quick_look_.close();
    if (menu_.is_open()) {
        menu_.close();
    }
    if (editor_.active()) {
        editor_.confirm();  // as a click elsewhere: the name typed is kept
    }
    press_.reset();
    band_press_.reset();
    end_band();
    if (pointer_target_ == Target::view) {
        view_pointer({.kind = ui::PointerEvent::Kind::leave}, Clock::now());
    } else if (pointer_target_ == Target::split_divider || pointer_target_ == Target::split_info) {
        send_pointer(pointer_target_, {.kind = ui::PointerEvent::Kind::leave}, Clock::now());
    }
    reset_split_drag();
}

void Browser::enter_pane() {
    if (pointer_inside_ && !button_held_) {
        dispatch_pointer({.kind = ui::PointerEvent::Kind::motion, .x = pointer_x_, .y = pointer_y_},
                         Clock::now());
    }
    redraw_();
}

bool Browser::room_for_tab() {
    if (tabs_.size() < kMaxTabs) {
        return true;
    }
    show_message(core::trnf("A window can have at most {} tab", "A window can have at most {} tabs",
                            kMaxTabs, kMaxTabs),
                 false);
    return false;
}

void Browser::new_tab() {
    if (!room_for_tab()) {
        return;
    }
    const std::shared_ptr<Folder> shown = current_folder();
    path_entry_.close();  // the field belongs to the tab that opened it
    open_tab(shown ? shown->path() : home_directory(), true);
}

void Browser::open_tab(const std::filesystem::path& directory, bool show) {
    if (!show) {
        open_tab_behind(directory);
        return;
    }
    if (!room_for_tab()) {
        return;
    }
    note_location();  // where the tab shown was, for its history
    const Mode mode = pane().mode;
    const Mode chosen = pane().chosen;
    const std::size_t from = active_;
    leave_pane();
    add_pane(from + 1);
    active_ = from + 1;
    pane().mode = mode;
    pane().chosen = chosen;
    pane().mode = mode_for(pane(), directory);  // a pane with nothing shown takes it at once
    open(directory);                            // into the new pane: its first step
    split_new_tab(directory);
    enter_pane();
}

void Browser::open_tab_behind(const std::filesystem::path& directory) {
    if (!room_for_tab()) {
        return;
    }
    note_location();
    const Mode mode = pane().mode;
    const Mode chosen = pane().chosen;
    const std::size_t from = active_;
    add_pane(from + 1);
    active_ = from + 1;
    pane().mode = mode;
    pane().chosen = chosen;
    pane().mode = mode_for(pane(), directory);  // set_mode() would replay the pointer here
    open(directory);
    split_new_tab(directory);
    active_ = from;
    show_message(core::trf("Opened “{}” in a new tab", directory.filename().string()), false);
    redraw_();
}

void Browser::open_tabs(const std::vector<std::filesystem::path>& folders) {
    const std::size_t from = active_;
    const std::size_t room = kMaxTabs - std::min(kMaxTabs, tabs_.size());
    for (std::size_t i = 0; i < std::min(folders.size(), room); ++i) {
        active_ = from + i;  // the next one goes after the last opened
        open_tab_behind(folders[i]);
    }
    active_ = from;
    if (folders.size() > room) {
        room_for_tab();  // says why the rest did not open
    } else if (folders.size() > 1) {
        show_message(core::trnf("Opened {} folders in new tabs", "Opened {} folders in new tabs",
                                folders.size(), folders.size()),
                     false);
    }
}

void Browser::open_or_select_tab(const std::filesystem::path& directory,
                                 const std::filesystem::path& alias) {
    const bool trash = fs::is_trash(directory);
    const auto matches = [&](const std::filesystem::path& shown_path) {
        return shown_path == directory || (!alias.empty() && shown_path == alias);
    };
    const auto pane_shows = [&](const Pane& target_pane) {
        const std::shared_ptr<Folder> shown = folder_of(target_pane);
        if (!shown) {
            return false;
        }
        if (trash) {
            return shown->is_trash();
        }
        return !shown->is_trash() && !shown->is_archive() && matches(shown->path());
    };
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        const Tab& tab = tabs_[i];
        const Pane& active_pane =
            tab.secondary_active && tab.secondary ? *tab.secondary : *tab.primary;
        if (pane_shows(active_pane)) {
            select_tab(i);
            return;
        }
    }
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        const Tab& tab = tabs_[i];
        if (pane_shows(*tab.primary)) {
            select_tab(i);
            if (tabs_.at(active_).secondary_active) {
                switch_pane();
            }
            return;
        }
        if (tab.secondary && pane_shows(*tab.secondary)) {
            select_tab(i);
            if (!tabs_.at(active_).secondary_active) {
                switch_pane();
            }
            return;
        }
    }
    path_entry_.close();
    stop_typing();
    if (!pick_ && tabs_.size() < kMaxTabs) {
        open_tab(directory, true);
    } else {
        open(directory);  // asked for from outside: shown all the same, Back returns
    }
}

void Browser::cancel_operation_result() {
    if (result_probing_) {
        result_probe_job_.cancel();
        ++result_probe_id_;
        result_probing_ = false;
    }
    if (pending_result_selection_ && pending_result_selection_->folder.lock() == current_folder()) {
        pending_result_selection_.reset();
    }
}

bool Browser::busy_for_result() const {
    return menu_.is_open() || drag_.has_value() || band_.has_value() || press_.has_value() ||
           band_press_.has_value() || split_divider_drag_ || split_info_drag_.has_value() ||
           drop_to_.has_value() || rename_panel_.is_open() || settings_.is_open() ||
           palette_.is_open() || path_entry_.active() || sidebar_.renaming() ||
           editor_.modified() || editor_.busy();
}

void Browser::refresh_current_folder() {
    if (const std::shared_ptr<Folder> shown = current_folder(); shown) {
        shown->reload();
        if (network_.probe_phone) {
            network_.probe_phone(shown->path(), {});
        }
        redraw_();
    }
}

void Browser::show_operation_result(const OperationsDone::Result& result) {
    const std::filesystem::path normal = result.folder.lexically_normal();
    if (normal.empty() || busy_for_result()) {
        return;
    }

    struct Probed {
        bool exists{false};
        std::filesystem::path resolved{};
        std::error_code error{};
    };

    result_probe_job_.cancel();
    const std::uint64_t request_id = ++result_probe_id_;
    result_probing_ = true;
    const std::size_t started_tab = active_;
    const std::uint64_t started_pane = pane().serial;
    const std::shared_ptr<Folder> started_folder = current_folder();
    const std::filesystem::path started_path =
        started_folder ? started_folder->path() : std::filesystem::path{};

    result_probe_job_ = watcher_.probe(
        normal,
        [normal](const core::CancelToken& token) {
            if (token.cancelled()) {
                return Probed{};
            }
            std::error_code error;
            if (!std::filesystem::is_directory(normal, error)) {
                return Probed{.error = error};
            }
            const std::filesystem::path canonical =
                std::filesystem::weakly_canonical(normal, error);
            return Probed{.exists = true, .resolved = error ? normal : canonical};
        },
        [this, alive = alive_, request_id, started_tab, started_pane, started_path, normal,
         names = result.names, started = result.started](Probed probed) mutable {
            if (!*alive || request_id != result_probe_id_) {
                return;
            }
            result_probing_ = false;
            const std::shared_ptr<Folder> active_folder = current_folder();
            const std::filesystem::path current_path =
                active_folder ? active_folder->path() : std::filesystem::path{};
            if (active_ != started_tab || pane().serial != started_pane ||
                current_path != started_path || busy_for_result()) {
                return;
            }
            if (!probed.exists) {
                const std::string name = normal.filename().string();
                const std::string label = name.empty() ? normal.string() : name;
                if (probed.error && probed.error != std::errc::no_such_file_or_directory &&
                    probed.error != std::errc::not_a_directory) {
                    show_message(
                        core::trf("“{}” could not be read: {}", label, probed.error.message()),
                        true);
                } else {
                    show_message(core::trf("{} no longer exists", label), true);
                }
                return;
            }
            pending_result_selection_.reset();
            open_or_select_tab(probed.resolved, normal);
            if (const std::shared_ptr<Folder> shown = current_folder();
                shown && (shown->path() == probed.resolved || shown->path() == normal)) {
                if (!shown->model().loading() &&
                    (shown->model().error() || !shown->model().watching())) {
                    refresh_current_folder();
                }
                if (!names.empty()) {
                    if (shown->model().loading()) {
                        pending_result_selection_ = PendingResultSelection{
                            .folder = shown, .names = std::move(names), .started = started};
                    } else {
                        select_present(*shown, names, started);
                    }
                }
            }
            redraw_();
        });
}

void Browser::open_or_select_tabs(const std::vector<std::filesystem::path>& folders) {
    struct Probed {
        bool exists{false};
        std::filesystem::path resolved;
    };

    struct OpenBatch {
        std::vector<std::filesystem::path> asked;
        std::vector<Probed> results;
        std::size_t left{0};
    };

    auto batch = std::make_shared<OpenBatch>();
    batch->asked.reserve(folders.size());
    for (const std::filesystem::path& folder : folders) {
        // lexically_normal() would turn "trash:///" into "trash:/".
        const std::filesystem::path normal =
            fs::is_trash(folder) ? fs::trash_path() : folder.lexically_normal();
        if (normal.empty() || std::ranges::find(batch->asked, normal) != batch->asked.end()) {
            continue;
        }
        batch->asked.push_back(normal);
    }
    if (batch->asked.empty()) {
        return;
    }
    batch->results.resize(batch->asked.size());

    const auto finish = [this, batch] {
        std::vector<std::filesystem::path> opened;
        opened.reserve(batch->results.size());
        for (std::size_t j = 0; j < batch->results.size(); ++j) {
            if (!batch->results[j].exists) {
                nordend::log::warn("open: {} is not a folder, ignoring", batch->asked[j].string());
                continue;
            }
            const std::filesystem::path& target = batch->results[j].resolved;
            if (std::ranges::find(opened, target) != opened.end()) {
                continue;
            }
            opened.push_back(target);
            open_or_select_tab(target, batch->asked[j]);
        }
    };

    for (std::size_t i = 0; i < batch->asked.size(); ++i) {
        if (fs::is_trash(batch->asked[i])) {
            batch->results[i] = Probed{.exists = true, .resolved = fs::trash_path()};
        } else {
            ++batch->left;
        }
    }
    if (batch->left == 0) {
        finish();
        return;
    }

    for (std::size_t i = 0; i < batch->asked.size(); ++i) {
        const std::filesystem::path& folder = batch->asked[i];
        if (fs::is_trash(folder)) {
            continue;
        }
        ++looking_;
        watcher_.probe(
            folder,
            [folder](const core::CancelToken& /*token*/) {
                std::error_code error;
                if (!std::filesystem::is_directory(folder, error)) {
                    return Probed{};
                }
                const std::filesystem::path canonical =
                    std::filesystem::weakly_canonical(folder, error);
                return Probed{.exists = true, .resolved = error ? folder : canonical};
            },
            [this, alive = alive_, batch, i, finish](Probed probed) {
                if (!*alive) {
                    return;
                }
                --looking_;
                batch->results[i] = std::move(probed);
                if (--batch->left == 0) {
                    finish();
                }
            });
    }
}

void Browser::close_tab(std::size_t index) {
    if (tabs_.size() <= 1 || index >= tabs_.size()) {
        return;  // the last tab stays: Ctrl+W does nothing then
    }
    remove_tab(index, true);
}

void Browser::remove_tab(std::size_t index, bool remember) {
    const bool shown = index == active_;
    if (remember || shown) {
        path_entry_.close();  // the field belongs to the tab that opened it
    }
    if (shown) {
        leave_pane();
    }
    if (remember) {
        remember_closed(index);
    }
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    idle_trim_.request();
    if (active_ > index || active_ >= tabs_.size()) {
        --active_;  // the one after it takes its place, or the one before when it was the last
    }
    if (shown) {
        enter_pane();
    } else {
        redraw_();
    }
}

void Browser::remember_closed(std::size_t index) {
    Tab& closing = tabs_.at(index);
    const std::shared_ptr<Folder> folder = folder_of(*closing.primary);
    if (!folder) {
        return;  // nothing shown yet: nothing to bring back
    }
    note_location(*closing.primary);  // its cursor now, also for a tab closed by its × while hidden
    if (closing.secondary) {
        note_location(*closing.secondary);
    }
    const std::shared_ptr<Folder> right =
        closing.secondary ? folder_of(*closing.secondary) : nullptr;
    closed_tabs_.push_back({
        .tab = tab_of(closing),
        .history = closing.primary->history,
        .here = closing.primary->here,
        .split_history =
            closing.secondary ? closing.secondary->history : std::vector<HistoryStep>{},
        .split_here = closing.secondary ? closing.secondary->here : 0,
        .index = index,
        .off_disk = is_virtual(*folder) || folder->is_archive(),
        .split_off_disk = right && (is_virtual(*right) || right->is_archive()),
    });
    if (closed_tabs_.size() > kMaxClosedTabs) {
        closed_tabs_.erase(closed_tabs_.begin());
    }
}

void Browser::reopen_tab() {
    if (closed_tabs_.empty()) {
        show_message(core::tr("No closed tab to reopen"), false);
        return;
    }
    ClosedTab closed = std::move(closed_tabs_.back());
    closed_tabs_.pop_back();
    if (closed.off_disk) {
        bring_back(std::move(closed));
        return;
    }
    const std::filesystem::path folder = closed.tab.folder;
    auto there = [folder](const core::CancelToken& /*token*/) { return folder_there(folder); };
    auto reopen = [this, alive = alive_, closed = std::move(closed)](bool found) mutable {
        if (!*alive) {
            return;
        }
        --looking_;
        if (!found) {
            const std::string name = closed.tab.folder.filename().string();
            show_message(
                core::trf("{} no longer exists", name.empty() ? closed.tab.folder.string() : name),
                true);
            return;
        }
        bring_back(std::move(closed));
    };
    ++looking_;
    watcher_.probe(folder, std::move(there), std::move(reopen));
}

void Browser::bring_back(ClosedTab closed) {
    if (!room_for_tab()) {
        closed_tabs_.push_back(std::move(closed));
        return;
    }
    note_location();  // where the tab shown was, for its history
    const std::size_t window_list = pane().details.list_size();
    const std::size_t window_grid = pane().grid.size_index();
    leave_pane();
    const std::size_t at = std::min(closed.index, tabs_.size());
    add_pane(at);  // the window's order, widths and hidden files
    active_ = at;
    restore_tab(closed.tab, window_list, window_grid);
    Tab& restored = tabs_.at(active_);
    if (closed.here < closed.history.size() &&
        closed.history[closed.here].folder == closed.tab.folder) {
        restored.primary->history = std::move(closed.history);
        restored.primary->here = closed.here;
    }
    if (restored.secondary && closed.tab.split && closed.split_here < closed.split_history.size() &&
        closed.split_history.at(closed.split_here).folder == closed.tab.split->folder) {
        restored.secondary->history = std::move(closed.split_history);
        restored.secondary->here = closed.split_here;
    }
    if (restored.secondary && closed.tab.split && !closed.split_off_disk) {
        drop_if_gone(restored.secondary->serial, closed.tab.split->folder, {});
    }
    enter_pane();
}

void Browser::open_tab_list(float x, float y) {
    const std::vector<std::string> titles = tab_titles();
    std::vector<MenuItem> items;
    items.reserve(tabs_.size());
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        MenuItem item;
        item.id = std::format("tab:{}", i);
        item.label = titles[i];
        item.keys = i < 9 ? std::format("Alt+{}", i + 1) : std::string{};
        item.radio = true;
        item.checked = i == active_;
        // By its number: a tab may open or close while the list is up.
        item.action = [this, serial = tabs_[i].primary->serial] {
            if (const auto found = find_pane(serial)) {
                select_tab(found->first);
            }
        };
        items.push_back(std::move(item));
    }
    menu_.open(x, y, std::move(items), false);
}

void Browser::select_tab(std::size_t index) {
    if (index >= tabs_.size()) {
        return;
    }
    if (index == active_) {
        tab_bar_.reveal();
        return;
    }
    path_entry_.close();  // the field belongs to the tab that opened it
    stop_typing();
    note_location();
    leave_pane();
    active_ = index;
    enter_pane();
}

std::shared_ptr<Folder> Browser::folder_of(const Pane& pane) {
    switch (pane.mode) {
        case Mode::grid:
            return pane.grid.folder();
        case Mode::details:
            return pane.details.folder();
        case Mode::columns:
            break;
    }
    return pane.columns.focused_folder();
}

std::string Browser::pane_title(const Pane& pane, const std::filesystem::path& home) {
    const std::shared_ptr<Folder> folder = folder_of(pane);
    if (!folder) {
        return {};
    }
    if (folder->is_trash()) {
        return core::tr("Trash");
    }
    if (folder->is_search()) {
        return results_title(folder->model().search().query);
    }
    if (folder->path() == home) {
        return core::tr("Home");
    }
    if (!folder->path().has_relative_path()) {
        return folder->path().string();  // the root
    }
    return folder->path().filename().string();
}

std::vector<std::string> Browser::tab_titles() const {
    const std::filesystem::path home = home_directory();
    std::vector<std::string> titles;
    titles.reserve(tabs_.size());
    for (const Tab& each : tabs_) {
        std::string title = pane_title(*each.primary, home);
        if (each.secondary) {
            const std::string right = pane_title(*each.secondary, home);
            if (!right.empty()) {
                title = title.empty() ? right : std::format("{} | {}", title, right);
            }
        }
        titles.push_back(std::move(title));
    }
    return titles;
}

std::vector<std::string> Browser::memory_lines() const {
    const auto mb = [](std::size_t bytes) {
        return std::format("{:.1f} MB", static_cast<double>(bytes) / 1e6);
    };
    std::vector<std::string> lines;
    if (finder_) {
        lines.push_back(
            std::format("finding files: {} paths, {}", finder_->entries(), mb(finder_->bytes())));
    }
    if (thumbnails_) {
        const Thumbnails::Usage usage = thumbnails_->usage();
        lines.push_back(
            std::format("thumbnails: {} slots, {} textures {} (budget {}), pixels "
                        "waiting {}",
                        usage.slots, usage.textures, mb(usage.texture_bytes),
                        mb(Thumbnails::kBudgetBytes), mb(usage.pixel_bytes)));
    }
    const QuickLook::Usage look = quick_look_.usage();
    lines.push_back(std::format("quick look: {} slots, textures {}, pixels kept {}", look.slots,
                                mb(look.texture_bytes), mb(look.pixel_bytes)));
    lines.push_back(std::format("glyph atlases: {}", mb(ui::Renderer::atlas_bytes())));
    std::size_t folders = 0;
    std::size_t entries = 0;
    for (std::size_t i = 0; i < pane().columns.column_count(); ++i) {
        ++folders;
        entries += pane().columns.column(i).folder().entries().size();
    }
    lines.push_back(std::format("columns: {} folders, {} entries", folders, entries));
    if (const std::shared_ptr<Folder> shown = current_folder();
        shown && pane().mode != Mode::columns) {
        lines.push_back(std::format("shown folder: {} entries", shown->entries().size()));
    }
    return lines;
}

void Browser::on_context_lost() {
    if (thumbnails_) {
        thumbnails_->on_context_lost();
    }
    quick_look_.on_context_lost();
}

std::vector<std::string> Browser::targets(const Folder& folder) const {
    if (quick_look_.is_open()) {
        const fs::Entry* const cursor = folder.cursor_entry();
        if (cursor == nullptr || cursor->name != quick_look_.shown()) {
            return {};
        }
        return {cursor->name};
    }
    std::vector<std::string> names = folder.selected_names();
    if (names.empty()) {
        if (const fs::Entry* const cursor = folder.cursor_entry()) {
            names.push_back(cursor->name);
        }
    }
    return names;
}

std::vector<const fs::Entry*> Browser::named_entries(const Folder& folder,
                                                     std::span<const std::string> names) {
    std::vector<const fs::Entry*> matched;
    if (names.empty()) {
        return matched;
    }
    std::unordered_set<std::string_view> wanted;
    wanted.reserve(names.size());
    for (const std::string& name : names) {
        wanted.insert(name);
    }
    const std::vector<fs::Entry>& entries = folder.entries();
    matched.reserve(std::min(names.size(), entries.size()));
    for (const fs::Entry& entry : entries) {
        if (wanted.contains(entry.name)) {
            matched.push_back(&entry);
        }
    }
    return matched;
}

void Browser::take_selection(bool cut) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    take_entries(*folder, targets(*folder), cut);
}

void Browser::take_entries(const Folder& folder, std::vector<std::string> names, bool cut) {
    if (names.empty()) {
        return;
    }
    const std::size_t count = names.size();
    const bool archive = folder.is_archive();
    clipboard_ = {
        .directory = folder.base(), .names = std::move(names), .cut = cut, .archive = archive};
    cut_marks_ = {};
    if (cut) {
        cut_marks_ = {.directory = clipboard_.directory,
                      .names = {clipboard_.names.begin(), clipboard_.names.end()}};
    }
    if (system_.offer) {
        // Other programs paste them too: file managers, browsers, terminals.
        std::vector<std::filesystem::path> paths;
        paths.reserve(clipboard_.names.size());
        for (const std::string& name : clipboard_.names) {
            paths.push_back(clipboard_.directory / name);
        }
        const std::string lines = path_lines(paths);
        std::vector<SystemClipboard::Format> formats{
            {std::string{kText}, lines}, {"UTF8_STRING", lines}, {"text/plain", lines}};
        // Files inside an archive are not on disk: other programs get their paths as text only
        // (Nordend's own Ctrl+V extracts them).
        if (!archive) {
            formats.insert(formats.begin(),
                           {{std::string{kGnomeFiles}, gnome_copied_files(cut, paths)},
                            {std::string{kUriList}, uri_list(paths)}});
        } else {
            formats.emplace_back(std::string{kArchiveDrag}, std::string{});
        }
        if (cut) {
            formats.emplace_back(std::string{kKdeCut}, "1");
        }
        system_.offer(std::move(formats));
    }
    std::string message;
    if (count == 1) {
        const std::string name = last_part(clipboard_.names.front());
        if (archive) {
            message = core::trf("Ctrl+V extracts “{}” where you want them", name);
        } else if (cut) {
            message = core::trf("Ctrl+V moves “{}” where you want them", name);
        } else {
            message = core::trf("Ctrl+V copies “{}” where you want them", name);
        }
    } else if (archive) {
        message = core::trnf("Ctrl+V extracts {} item where you want them",
                             "Ctrl+V extracts {} items where you want them", count, count);
    } else if (cut) {
        message = core::trnf("Ctrl+V moves {} item where you want them",
                             "Ctrl+V moves {} items where you want them", count, count);
    } else {
        message = core::trnf("Ctrl+V copies {} item where you want them",
                             "Ctrl+V copies {} items where you want them", count, count);
    }
    show_message(message, false);
}

void Browser::copy_text(std::string text, std::string message) {
    // The clipboard holds text now, not files: Ctrl+V has nothing to paste here.
    clipboard_ = {};
    cut_marks_ = {};
    if (message.empty()) {
        const auto lines = static_cast<std::size_t>(std::ranges::count(text, '\n')) + 1;
        const std::size_t characters = column_at_byte(text, text.size());
        message = lines == 1 ? core::trnf("Copied {} character", "Copied {} characters", characters,
                                          characters)
                             : core::trnf("Copied {} line", "Copied {} lines", lines, lines);
    }
    if (system_.offer) {
        system_.offer({{std::string{kText}, text}, {"UTF8_STRING", text}, {"text/plain", text}});
    }
    show_message(message, false);
}

void Browser::copy_path() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    if (folder->is_search()) {
        const std::vector<std::string> names = targets(*folder);
        if (!names.empty()) {
            // The searched folder is not where they are.
            std::vector<std::filesystem::path> paths;
            paths.reserve(names.size());
            for (const std::string& name : names) {
                paths.push_back(folder->base() / name);
            }
            const std::size_t count = paths.size();
            copy_text(path_lines(paths),
                      count == 1 ? core::trf("Copied {}", paths.front().string())
                                 : core::trnf("Copied {} path", "Copied {} paths", count, count));
            return;
        }
        if (quick_look_.is_open()) {
            return;
        }
    }
    // The entries' paths are Ctrl+C's: as text, other programs paste them too.
    std::string path = folder->base().string();
    std::string message = core::trf("Copied {}", path);
    copy_text(std::move(path), std::move(message));
}

void Browser::paste() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || refuse_writing(*folder)) {
        return;
    }
    if (system_.owned && system_.types && (system_.read || system_.receive) && !system_.owned()) {
        // Another program's: files first, else a picture or text saved as a file.
        const std::vector<std::string> types = system_.types();
        const auto has = [&types](std::string_view type) {
            return std::ranges::find(types, type) != types.end();
        };
        const bool gnome = has(kGnomeFiles);
        if (system_.read && (gnome || has(kUriList))) {
            const std::uint64_t generation = system_.generation ? system_.generation() : 0;
            const auto read_files = [this, gnome, generation,
                                     destination = folder->path()](bool kde_cut) {
                ++operations_;
                system_.read(
                    std::string{gnome ? kGnomeFiles : kUriList},
                    [this, alive = alive_, gnome, kde_cut, generation,
                     destination](const std::optional<std::string>& data) {
                        if (!*alive) {
                            return;
                        }
                        --operations_;
                        std::optional<ClipboardFiles> files;
                        if (data) {
                            files = gnome ? parse_gnome_copied_files(*data) : parse_uri_list(*data);
                        }
                        if (!files) {
                            show_message(core::tr("The clipboard could not be read"), true);
                            return;
                        }
                        files->cut = files->cut || kde_cut;
                        paste_files(destination, *files, generation);
                    });
            };
            if (!gnome && has(kKdeCut)) {
                // KDE says "cut" in a type of its own.
                ++operations_;
                system_.read(std::string{kKdeCut}, [this, alive = alive_, read_files](
                                                       const std::optional<std::string>& data) {
                    if (!*alive) {
                        return;
                    }
                    --operations_;
                    read_files(data && data->starts_with('1'));
                });
            } else {
                read_files(false);
            }
            return;
        }
        if (const std::optional<DropContent> content = drop_content(types);
            content && system_.receive) {
            save_content(folder->path(), system_.receive(content->type), content->kind,
                         ContentSource::clipboard);
            return;
        }
        if (!types.empty()) {
            show_message(core::tr("The clipboard holds no files"), false);
            return;
        }
    }
    if (clipboard_.names.empty()) {
        show_message(core::tr("Nothing to paste: Ctrl+C or Ctrl+X first"), false);
        return;
    }
    const bool cut = clipboard_.cut;
    const bool extract = clipboard_.archive;
    submit({.kind = cut ? fs::TransferKind::move : fs::TransferKind::copy,
            .source = clipboard_.directory,
            .names = clipboard_.names,
            .destination = folder->path(),
            .force_copy = false,
            .from_archive = extract},
           open_batch(Purpose::user, cut ? FileOperation::Kind::move : FileOperation::Kind::copy));
    if (cut) {
        clipboard_ = {};  // moved once: there is nothing left to move
        cut_marks_ = {};
        if (system_.clear) {
            system_.clear();
        }
    }
    set_initial_transfer_detail(getting_ready(extract, cut));
    redraw_();
}

std::uint64_t Browser::open_batch(Purpose purpose, FileOperation::Kind kind) {
    const std::uint64_t id = ++batch_ids_;
    batches_.emplace(
        id, Batch{.purpose = purpose,
                  .kind = kind,
                  .pending = 0,
                  .items = {},
                  .failed = false,
                  .no_undo = false,
                  .undo = purpose == Purpose::user ? nullptr : std::make_shared<fs::UndoBatch>()});
    return id;
}

namespace {

std::string transfer_title(const fs::TransferRequest& request) {
    const std::size_t count = request.names.size();
    const std::string destination = request.destination.has_filename()
                                        ? request.destination.filename().string()
                                        : request.destination.string();
    switch (request.kind) {
        case fs::TransferKind::copy:
            return request.from_archive
                       ? core::trnf("Extracting {} item → {}", "Extracting {} items → {}", count,
                                    count, destination)
                       : core::trnf("Copying {} item → {}", "Copying {} items → {}", count, count,
                                    destination);
        case fs::TransferKind::move:
            return core::trnf("Moving {} item → {}", "Moving {} items → {}", count, count,
                              destination);
        case fs::TransferKind::trash:
            return core::trnf("Moving {} item to Trash", "Moving {} items to Trash", count, count);
        case fs::TransferKind::restore:
            return core::trnf("Restoring {} item", "Restoring {} items", count, count);
        case fs::TransferKind::swap:
            return core::trnf("Swapping {} replaced file", "Swapping {} replaced files",
                              request.kept.size(), request.kept.size());
        case fs::TransferKind::erase:
            return core::trnf("Deleting {} item", "Deleting {} items", count, count);
        case fs::TransferKind::empty_trash:
            return std::string{core::tr("Emptying Trash")};
        case fs::TransferKind::compress:
            return core::trf("Compressing into “{}”", request.archive_name);
        case fs::TransferKind::link:
            return core::trnf("Creating {} link → {}", "Creating {} links → {}", count, count,
                              destination);
    }
    return {};
}

std::filesystem::path normalize_dir(const std::filesystem::path& path) {
    std::filesystem::path normal = path.lexically_normal();
    if (normal.has_relative_path() && normal.filename().empty()) {
        normal = normal.parent_path();
    }
    return normal;
}

std::filesystem::path source_dir_of(const std::filesystem::path& path) {
    if (path.empty() || fs::is_trash(path)) {
        return {};
    }
    if (fs::is_search(path)) {
        const std::filesystem::path root = fs::search_place(path).root;
        return root.empty() ? std::filesystem::path{} : normalize_dir(root);
    }
    return normalize_dir(path);
}

std::vector<std::filesystem::path> transfer_paths_of(const fs::TransferRequest& request) {
    std::vector<std::filesystem::path> paths;
    std::unordered_set<std::string> seen;
    const auto add = [&paths, &seen](const std::filesystem::path& path) {
        const std::filesystem::path dir = source_dir_of(path);
        if (!dir.empty() && seen.insert(dir.native()).second) {
            paths.push_back(dir);
        }
    };
    add(request.source);
    if (request.kind != fs::TransferKind::trash) {
        add(request.destination);
    }
    add(request.trash_top);
    add(request.root);
    for (const fs::KeptFile& file : request.kept) {
        add(file.to.parent_path());
        add(file.trashed.parent_path());
    }
    if (request.kind == fs::TransferKind::restore ||
        (request.kind == fs::TransferKind::erase && fs::is_trash(request.source))) {
        for (const std::string& name : request.names) {
            const std::filesystem::path path{name};
            if (path.is_absolute()) {
                add(path.parent_path());
            }
        }
    } else if (request.kind == fs::TransferKind::empty_trash) {
        if (!request.only.empty()) {
            for (const std::filesystem::path& item : request.only) {
                add(item.parent_path());
            }
        } else {
            for (const std::string& trash : request.names) {
                add(std::filesystem::path{trash});
            }
        }
    }
    return paths;
}

bool path_inside_mount(const std::filesystem::path& path, const std::filesystem::path& mount) {
    const std::filesystem::path normal_mount = normalize_dir(mount);
    if (normal_mount.empty()) {
        return false;
    }
    const std::filesystem::path normal_path = normalize_dir(path);
    return std::ranges::mismatch(normal_mount, normal_path).in1 == normal_mount.end();
}

bool item_inside_mount(const std::filesystem::path& source, const std::vector<std::string>& names,
                       const std::filesystem::path& mount) {
    if (source.empty() || names.empty() || !path_inside_mount(mount, source)) {
        return false;
    }
    const std::string rel = mount.lexically_relative(source).generic_string();
    if (rel.empty() || rel == ".") {
        return true;
    }
    for (const std::string& name : names) {
        if (name.empty()) {
            continue;
        }
        if (name == rel ||
            (name.size() > rel.size() && name.starts_with(rel) && name[rel.size()] == '/')) {
            return true;
        }
        if ((name.front() == '/' || name.starts_with("./") ||
             name.find("..") != std::string::npos) &&
            path_inside_mount(source / name, mount)) {
            return true;
        }
    }
    return false;
}

}  // namespace

void Browser::set_mountinfo(std::filesystem::path path) {
    place_sources_.mountinfo = std::move(path);
    if (thumbnails_) {
        thumbnails_->set_mountinfo(place_sources_.mountinfo);
    }
    for_each_pane([this](Pane& each) {
        each.columns.set_mount_table(place_sources_.mountinfo);
        each.grid.set_mount_table(place_sources_.mountinfo);
        each.details.set_mount_table(place_sources_.mountinfo);
    });
}

fs::TransferId Browser::submit(fs::TransferRequest request, std::uint64_t batch,
                               std::optional<std::uint64_t> empty_clipboard) {
    if (request.mount_table == "/proc/self/mountinfo") {
        request.mount_table = place_sources_.mountinfo;
    }
    request.trash = home_trash_;
    std::string title;
    bool in_series = false;
    if (const auto it = batches_.find(batch); it != batches_.end()) {
        ++it->second.pending;
        request.batch = it->second.undo;
        request.undo = request.batch != nullptr;
        if (it->second.extract) {
            in_series = true;
            title = core::trf("Extracting “{}”", request.source.filename().string());
        } else if (it->second.retry) {
            in_series = true;
            title = it->second.retry->title;
        }
    }
    if (title.empty()) {
        title = transfer_title(request);
    }
    std::vector<std::filesystem::path> paths = transfer_paths_of(request);
    std::filesystem::path item_source;
    std::vector<std::string> item_names;
    if (request.kind != fs::TransferKind::restore &&
        request.kind != fs::TransferKind::empty_trash &&
        !(request.kind == fs::TransferKind::erase && fs::is_trash(request.source))) {
        item_source = source_dir_of(request.source);
        if (!item_source.empty()) {
            item_names = request.names;
        }
    }
    if (!in_series && transfers_pending() == 0) {
        operation_started_ = std::chrono::steady_clock::now();
    }
    const fs::TransferId id = transfers_.submit(std::move(request));
    submitted_.push_back({.id = id,
                          .batch = batch,
                          .empty_clipboard = empty_clipboard,
                          .at = Folder::PickClock::now(),
                          .title = std::move(title),
                          .paths = std::move(paths),
                          .item_source = std::move(item_source),
                          .item_names = std::move(item_names)});
    if (!active_transfer_) {
        active_transfer_ = id;
    } else {
        update_transfer_bar();
    }
    sync_operations();
    sync_quit_confirm();
    return id;
}

bool Browser::can_paste() const {
    if (system_.owned && system_.types && (system_.read || system_.receive) && !system_.owned()) {
        // The same choice as paste(): another program's offer, when there is one.
        const std::vector<std::string> types = system_.types();
        if (!types.empty()) {
            if (system_.read && std::ranges::any_of(types, [](std::string_view type) {
                    return type == kGnomeFiles || type == kUriList;
                })) {
                return true;
            }
            return system_.receive && drop_content(types).has_value();
        }
    }
    return !clipboard_.names.empty();
}

void Browser::paste_files(const std::filesystem::path& destination, const ClipboardFiles& files,
                          std::uint64_t generation) {
    if (fs::is_trash(destination) || fs::is_search(destination)) {
        return;
    }
    if (files.paths.empty()) {
        show_message(files.refused > 0 ? core::tr("Only files on this computer can be pasted")
                                       : core::tr("The clipboard holds no files"),
                     false);
        return;
    }
    transfer_paths(destination, files.paths, files.cut,
                   files.cut ? std::optional{generation} : std::nullopt);
}

void Browser::transfer_paths(const std::filesystem::path& destination,
                             const std::vector<std::filesystem::path>& paths, bool move,
                             std::optional<std::uint64_t> empty_clipboard, bool from_archive,
                             const std::filesystem::path& base) {
    with_sources({paths}, base,
                 [this, destination, move, empty_clipboard,
                  from_archive](std::vector<fs::SourceItems> sources) {
                     // One operation for Ctrl+Z.
                     const std::uint64_t batch =
                         open_batch(Purpose::user,
                                    move ? FileOperation::Kind::move : FileOperation::Kind::copy);
                     for (auto& [source, names] : sources) {
                         submit({.kind = move ? fs::TransferKind::move : fs::TransferKind::copy,
                                 .source = source,
                                 .names = std::move(names),
                                 .destination = destination,
                                 .force_copy = false,
                                 .from_archive = from_archive},
                                batch, empty_clipboard);
                     }
                     set_initial_transfer_detail(getting_ready(from_archive, move));
                     redraw_();
                 });
}

std::shared_ptr<const Browser::OtherPaneTransfer> Browser::other_pane_transfer(
    const Folder& source) const {
    const Pane* const other = inactive_pane();
    if (other == nullptr || source.is_trash()) {
        return nullptr;
    }
    const std::vector<std::string> names = targets(source);
    if (names.empty()) {
        return nullptr;
    }
    const std::shared_ptr<Folder> target = folder_of(*other);
    if (!target || target->path().empty() || target->is_trash() || target->is_search() ||
        target->is_archive() || target->is_phone() || target->path() == source.path()) {
        return nullptr;
    }
    std::vector<std::filesystem::path> paths;
    paths.reserve(names.size());
    const std::filesystem::path& base = source.base();
    for (const std::string& name : names) {
        paths.push_back(base / name);
    }
    if (!refusal(target->path(), paths).empty()) {
        return nullptr;
    }
    const bool from_archive = source.is_archive();
    return std::make_shared<const OtherPaneTransfer>(OtherPaneTransfer{
        .destination = target->path(),
        .base = from_archive ? std::filesystem::path{} : base,
        .paths = std::move(paths),
        .from_archive = from_archive,
        .can_move = !from_archive && !source.is_phone(),
    });
}

void Browser::transfer_to_other_pane(const OtherPaneTransfer& transfer, bool move) {
    if (transfer.paths.empty() || transfer.destination.empty()) {
        return;
    }
    if (transfer.from_archive) {
        if (move) {
            return;
        }
        transfer_paths(transfer.destination, transfer.paths, false, std::nullopt, true);
        return;
    }
    transfer_paths(transfer.destination, transfer.paths, move, std::nullopt, false, transfer.base);
}

void Browser::with_sources(std::vector<std::vector<std::filesystem::path>> turns,
                           const std::filesystem::path& base,
                           std::function<void(std::vector<fs::SourceItems>)> then) {
    const std::vector<std::filesystem::path>& paths = turns.front();
    if (!base.empty()) {
        fs::SourceItems items{.folder = base, .names = {}};
        const std::size_t skip = (base / "").native().size();
        for (const std::filesystem::path& path : paths) {
            items.names.push_back(path.native().substr(skip));
        }
        then({std::move(items)});
        return;
    }
    const auto folder_of = [](const std::filesystem::path& path) {
        const std::string_view text = path.native();
        return text.substr(0, text.rfind('/') + 1);
    };
    if (turns.size() == 1 && std::ranges::all_of(paths, [&](const std::filesystem::path& path) {
            return folder_of(path) == folder_of(paths.front());
        })) {
        std::vector<fs::SourceItems> one;
        for (auto& [folder, names] : by_folder(paths)) {
            one.push_back({.folder = std::move(folder), .names = std::move(names)});
        }
        then(std::move(one));
        return;
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [turns = std::move(turns)](const core::CancelToken& /*token*/) {
            std::vector<fs::SourceItems> sources;
            for (const std::vector<std::filesystem::path>& turn : turns) {
                std::ranges::move(fs::by_disk(turn), std::back_inserter(sources));
            }
            return sources;
        },
        [this, alive = alive_, then = std::move(then)](std::vector<fs::SourceItems> sources) {
            if (*alive) {
                --operations_;
                then(std::move(sources));
            }
        });
}

void Browser::paste_text() {
    if (!system_.types || !system_.read) {
        return;
    }
    const std::vector<std::string> types = system_.types();
    for (const std::string_view type : kTextTypes) {
        if (std::ranges::find(types, type) == types.end()) {
            continue;
        }
        ++operations_;
        system_.read(std::string{type},
                     [this, alive = alive_, for_card = network_auth_.is_open(),
                      input = network_auth_.input()](std::optional<std::string> text) {
                         if (!*alive) {
                             return;
                         }
                         --operations_;
                         if (!text) {
                             return;
                         }
                         // Into the field that has the keyboard, in take_key()'s order.
                         if (for_card || network_auth_.is_open()) {
                             // Asked for in another field or for another server: dropped.
                             if (for_card && network_auth_.input() == input) {
                                 network_auth_.paste(*text);
                             }
                             ::explicit_bzero(text->data(), text->size());
                         } else if (rename_panel_.is_open()) {
                             rename_panel_.paste(*text);
                         } else if (settings_.is_open()) {
                             settings_.paste(*text);
                         } else if (palette_.is_open()) {
                             palette_.paste(*text);
                         } else if (path_entry_.active()) {
                             path_entry_.paste(*text);
                         } else if (editor_.active()) {
                             editor_.paste(*text);
                         } else if (sidebar_.renaming()) {
                             sidebar_.paste(*text);
                         } else {
                             pick_bar_.paste(*text);  // nothing unless its name has the keyboard
                             sync_save_filter_from_name();
                         }
                     });
        return;
    }
}

bool Browser::text_field_key(const ui::KeyEvent& event) {
    if (event.modifiers != ui::Modifiers{.ctrl = true}) {
        return false;
    }
    if (event.keysym == XKB_KEY_v || event.keysym == XKB_KEY_V) {
        paste_text();
        return true;
    }
    const bool cut = event.keysym == XKB_KEY_x || event.keysym == XKB_KEY_X;
    if (!cut && event.keysym != XKB_KEY_c && event.keysym != XKB_KEY_C) {
        return false;
    }
    std::string text;
    if (network_auth_.is_open()) {
        text = cut ? network_auth_.cut() : network_auth_.selected_text();
    } else if (rename_panel_.is_open()) {
        text = cut ? rename_panel_.cut() : rename_panel_.field().selected_text();
    } else if (settings_.is_open()) {
        text = cut ? settings_.cut() : settings_.field().selected_text();
    } else if (palette_.is_open()) {
        text = cut ? palette_.cut() : palette_.field().selected_text();
    } else if (path_entry_.active()) {
        text = cut ? path_entry_.cut() : path_entry_.field().selected_text();
    } else if (editor_.active()) {
        text = cut ? editor_.cut() : editor_.field().selected_text();
    } else if (sidebar_.renaming()) {
        text = cut ? sidebar_.cut() : sidebar_.field().selected_text();
    } else if (pick_bar_.name_focused()) {
        text = cut ? pick_bar_.cut() : pick_bar_.field().selected_text();
        if (cut) {
            sync_save_filter_from_name();
        }
    }
    if (!text.empty()) {
        copy_text(std::move(text));
    }
    return true;
}

bool Browser::typing_in_field() const {
    if (rename_panel_.is_open()) {
        return true;
    }
    if (disk_usage_panel_.is_open() || operations_panel_.is_open()) {
        return false;
    }
    if (settings_.is_open() || palette_.is_open()) {
        return true;
    }
    if (menu_.is_open()) {
        return false;
    }
    return path_entry_.active() || editor_.active() || sidebar_.renaming();
}

bool Browser::conflict_asks() const {
    return conflict_.is_open() && !confirm_.is_open() && !typing_in_field();
}

bool Browser::confirm_asks() const {
    return confirm_.is_open() && (confirm_.shown() != unpack_question_ || !typing_in_field());
}

void Browser::clipboard_lost() {
    clipboard_ = {};
    if (!cut_marks_.names.empty()) {
        cut_marks_ = {};
        redraw_();
    }
}

std::vector<std::filesystem::path> Browser::clipboard_paths() const {
    if (clipboard_.names.empty() || clipboard_.archive) {
        return {};
    }
    std::vector<std::filesystem::path> paths;
    paths.reserve(clipboard_.names.size());
    for (const std::string& name : clipboard_.names) {
        paths.push_back(clipboard_.directory / name);
    }
    return paths;
}

namespace {

// The names going and the darktable sidecars that go with them.
std::unordered_set<std::string> going_with_sidecars(const Folder& folder,
                                                    const std::vector<std::string>& names) {
    std::vector<std::string> listing;
    listing.reserve(folder.entries().size());
    for (const fs::Entry& entry : folder.entries()) {
        listing.push_back(entry.name);
    }
    std::unordered_set<std::string> going{names.begin(), names.end()};
    const fs::SidecarIndex sidecars{listing};
    for (const std::string& name : names) {
        for (std::string& sidecar : sidecars.of(name)) {
            going.insert(std::move(sidecar));
        }
    }
    // Search results may list what is inside a folder that goes.
    for (std::size_t i = 0; folder.is_search() && i < listing.size(); ++i) {
        for (std::size_t at = listing[i].rfind('/'); at != std::string::npos && at > 0;
             at = listing[i].rfind('/', at - 1)) {
            if (going.contains(listing[i].substr(0, at))) {
                going.insert(listing[i]);
                break;
            }
        }
    }
    return going;
}

}  // namespace

void Browser::cursor_after(Folder& folder, const std::unordered_set<std::string>& going) {
    const std::vector<fs::Entry>& entries = folder.entries();
    std::size_t last = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (going.contains(entries[i].name)) {
            last = i;
        }
    }
    std::string next;
    for (std::size_t i = last + 1; i < entries.size() && next.empty(); ++i) {
        if (!going.contains(entries[i].name)) {
            next = entries[i].name;
        }
    }
    for (std::size_t i = last; i-- > 0 && next.empty();) {
        if (!going.contains(entries[i].name)) {
            next = entries[i].name;
        }
    }
    if (next.empty()) {
        folder.set_cursor(std::nullopt);
    } else {
        folder.select_name(std::move(next));
    }
}

bool Browser::deletes_from_server(const Folder& folder) const {
    return !pick_ && !folder.is_archive() && folder.is_gvfs_share();
}

void Browser::trash() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    if (deletes_from_server(*folder)) {
        std::string title =
            names.size() == 1
                ? core::trf("Delete “{}” from the server?", last_part(names.front()))
                : core::trnf("Delete {} items from the server?", "Delete {} items from the server?",
                             names.size(), names.size());
        fs::TransferRequest request{.kind = fs::TransferKind::erase,
                                    .source = folder->base(),
                                    .names = names,
                                    .destination = {},
                                    .force_copy = false};
        ask_erase(
            std::move(request), std::move(title),
            [weak = std::weak_ptr<Folder>{folder}, going = going_with_sidecars(*folder, names)] {
                if (const std::shared_ptr<Folder> target = weak.lock()) {
                    cursor_after(*target, going);
                }
            },
            core::tr("The share has no trash Nordend can use. This cannot be undone here."), true);
        return;
    }
    // The cursor goes on to the first entry after the last one trashed that stays (else the one
    // before them): their darktable sidecars go too.
    const std::unordered_set<std::string> going = going_with_sidecars(*folder, names);
    submit({.kind = fs::TransferKind::trash,
            .source = folder->base(),
            .names = std::move(names),
            .destination = home_trash_,
            .force_copy = false},
           open_batch(Purpose::user, FileOperation::Kind::trash));
    cursor_after(*folder, going);
    redraw_();
}

void Browser::restore() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || !folder->is_trash()) {
        return;
    }
    const std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    // The engine is given where the items are; it finds their sidecars itself.
    std::vector<std::string> paths;
    for (const fs::Entry* const entry : named_entries(*folder, names)) {
        paths.push_back(folder->path_of(*entry).string());
    }
    submit({.kind = fs::TransferKind::restore,
            .source = folder->path(),
            .names = std::move(paths),
            .destination = {},
            .force_copy = false},
           open_batch(Purpose::user, FileOperation::Kind::restore));
    cursor_after(*folder, going_with_sidecars(*folder, names));
    redraw_();
}

namespace {

// What the card says will go: "With its darktable sidecar · 21.3 MB", "12 items · 412 MB · 1203
// files and folders in all".
std::string erase_detail(const fs::ErasePlan& plan, bool emptying) {
    std::vector<std::string> parts;
    const std::size_t items = plan.names.size();
    if (emptying) {
        parts.push_back(core::trnf("{} item", "{} items", items, items));
    } else if (plan.sidecars == 1) {
        parts.emplace_back(items == 1 ? core::tr("With its darktable sidecar")
                                      : core::tr("With 1 darktable sidecar"));
    } else if (plan.sidecars > 1) {
        parts.push_back(core::trf("With {} darktable sidecars", plan.sidecars));
    }
    parts.push_back(format_size(plan.bytes));
    if (plan.entries > plan.items.size()) {
        parts.push_back(core::trnf("{} files and folders in all", "{} files and folders in all",
                                   plan.entries, plan.entries));
    }
    if (const std::size_t mounted = plan.mounted.size(); mounted > 0) {
        parts.push_back(core::trnf("{} stays, a disk is mounted in it",
                                   "{} stay, disks are mounted in them", mounted, mounted));
    }
    std::string text;
    for (const std::string& part : parts) {
        text += text.empty() ? part : " · " + part;
    }
    return text;
}

}  // namespace

void Browser::erase() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    std::string title =
        names.size() == 1 ? core::trf("Delete “{}” permanently?", last_part(names.front()))
                          : core::trnf("Delete {} items permanently?",
                                       "Delete {} items permanently?", names.size(), names.size());
    fs::TransferRequest request{.kind = fs::TransferKind::erase,
                                .source = folder->base(),
                                .names = {},
                                .destination = {},
                                .force_copy = false};
    if (folder->is_trash()) {
        // Where the items are; the engine finds their sidecars itself.
        for (const fs::Entry* const entry : named_entries(*folder, names)) {
            request.names.push_back(folder->path_of(*entry).string());
        }
        // By place: their names may change before the answer.
        std::unordered_set<std::string> places{request.names.begin(), request.names.end()};
        ask_erase(std::move(request), std::move(title),
                  [weak = std::weak_ptr<Folder>{folder}, places = std::move(places)] {
                      const std::shared_ptr<Folder> target = weak.lock();
                      if (!target) {
                          return;
                      }
                      std::vector<std::string> going;
                      for (const fs::Entry& entry : target->entries()) {
                          if (places.contains(target->path_of(entry).string())) {
                              going.push_back(entry.name);
                          }
                      }
                      if (!going.empty()) {
                          cursor_after(*target, going_with_sidecars(*target, going));
                      }
                  });
        return;
    }
    request.names = names;
    ask_erase(std::move(request), std::move(title),
              [weak = std::weak_ptr<Folder>{folder}, going = going_with_sidecars(*folder, names)] {
                  if (const std::shared_ptr<Folder> target = weak.lock()) {
                      cursor_after(*target, going);
                  }
              });
}

void Browser::empty_trash() {
    ask_erase({.kind = fs::TransferKind::empty_trash,
               .source = fs::trash_path(),
               .names = {},
               .destination = {},
               .force_copy = false},
              core::tr("Empty the trash?"), nullptr);
}

void Browser::ask_erase(fs::TransferRequest request, std::string title, std::function<void()> after,
                        std::string note, bool require_gvfs_share) {
    if (erase_) {
        const ConfirmDialog::Id previous = erase_->confirm_id;
        erase_.reset();
        confirm_.close(previous);
    }
    if (request.mount_table == "/proc/self/mountinfo") {
        request.mount_table = place_sources_.mountinfo;
    }
    const std::uint64_t id = ++erase_ids_;
    const bool emptying = request.kind == fs::TransferKind::empty_trash;
    std::string card_note =
        note.empty() ? std::string{core::tr("Nothing goes to the trash: this cannot be undone.")}
                     : std::move(note);
    const ConfirmDialog::Id confirm_id = confirm_.open(
        std::move(title), core::tr("Adding up the size…"),
        emptying ? core::tr("Empty") : core::tr("Delete"),
        [this, id](bool confirmed) {
            if (!erase_ || erase_->id != id) {
                return;
            }
            if (!confirmed) {
                erase_.reset();  // Escape: nothing goes
                return;
            }
            erase_->confirmed = true;
            if (erase_->planned) {
                submit_erase();
            }
        },
        std::move(card_note));
    erase_ = PendingErase{.id = id,
                          .confirm_id = confirm_id,
                          .request = request,
                          .planned = false,
                          .confirmed = false,
                          .after = std::move(after)};
    // The trashes are found on the worker: a disk that does not answer does not stop the loop.
    std::optional<fs::TrashSources> sources;
    if (emptying) {
        sources = fs::trash_sources();
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [request = std::move(request), sources,
         require_gvfs_share](const core::CancelToken& token) mutable {
            if (require_gvfs_share) {
                // Looked up again: a link the folder was reached by may lead elsewhere now.
                const std::string mounts = fs::read_proc_file(request.mount_table);
                if (!fs::is_gvfs_share_path(mounts, request.source)) {
                    fs::ErasePlan refused;
                    refused.refused = core::tr("No longer on a network share: nothing was deleted");
                    return std::pair{std::move(request), std::move(refused)};
                }
            }
            if (sources) {
                for (const fs::TrashDir& trash : fs::existing_trashes(*sources)) {
                    request.names.push_back(trash.path.string());
                }
            }
            fs::ErasePlan plan = fs::plan_erase(request, token);
            return std::pair{std::move(request), std::move(plan)};
        },
        [this, alive = alive_, id,
         emptying](const std::pair<fs::TransferRequest, fs::ErasePlan>& planned) {
            if (!*alive) {
                return;
            }
            --operations_;
            if (!erase_ || erase_->id != id) {
                return;  // given up, or another one asked since
            }
            const auto& [complete, plan] = planned;
            if (!plan.refused.empty()) {
                const ConfirmDialog::Id card = erase_->confirm_id;
                erase_.reset();
                confirm_.close(card);
                show_message(plan.refused, true);
                return;
            }
            if (!plan.mounted.empty() && (!emptying || plan.names.empty())) {
                // Never another disk's files: unmounted first, or not at all.
                const ConfirmDialog::Id card = erase_->confirm_id;
                erase_.reset();
                confirm_.close(card);
                const fs::MountedItem& item = plan.mounted.front();
                show_message(
                    item.at_item
                        ? core::trf("“{}” cannot be deleted: a disk is mounted there. Unmount it "
                                    "first.",
                                    item.name)
                        : core::trf("“{}” cannot be deleted: a disk is mounted in it ({}). "
                                    "Unmount it first.",
                                    item.name, item.point.string()),
                    true);
                return;
            }
            if (plan.names.empty()) {
                const ConfirmDialog::Id card = erase_->confirm_id;
                erase_.reset();
                confirm_.close(card);
                if (emptying) {
                    show_message(core::tr("The trash is empty already"), false);
                } else {
                    show_message(plan.errors.empty() ? std::string{core::tr("Nothing to delete")}
                                                     : plan.errors.front(),
                                 !plan.errors.empty());
                }
                return;
            }
            erase_->request = complete;
            if (emptying) {
                erase_->request.only = plan.items;
            }
            erase_->planned = true;
            confirm_.set_detail(erase_->confirm_id, erase_detail(plan, emptying));
            if (erase_->confirmed) {
                submit_erase();
            }
        });
}

void Browser::submit_erase() {
    if (!erase_) {
        return;
    }
    const bool emptying = erase_->request.kind == fs::TransferKind::empty_trash;
    if (erase_->after) {
        erase_->after();  // not before: a refused delete leaves the cursor where it was
    }
    submit(std::move(erase_->request), 0);
    erase_.reset();
    remember({.kind = FileOperation::Kind::erase, .items = {}, .modes = {}});  // no way back
    set_initial_transfer_detail(std::string{emptying ? core::tr("Getting ready to empty the trash…")
                                                     : core::tr("Getting ready to delete…")});
    redraw_();
}

void Browser::place_menu(const fs::Place& place, float x, float y) {
    if (place.is_gvfs_device()) {
        ++menu_generation_;
        menu_loaders_.clear();
        const bool connecting =
            place.network.connecting ||
            (!place.network.uri.empty() && connecting_.contains(place.network.uri));
        std::vector<MenuItem> items;
        MenuItem open_item;
        open_item.id = "open_device";
        open_item.label = core::tr("Open");
        open_item.enabled = !connecting;
        open_item.action = [this, place] { open_place(place); };
        items.push_back(std::move(open_item));
        if (!pick_ && !place.network.needs_rules) {
            MenuItem open_new_tab;
            open_new_tab.id = "open_device_tab";
            open_new_tab.label = core::trn("Open in New Tab", "Open in New Tabs", 1);
            open_new_tab.enabled = !connecting;
            open_new_tab.action = [this, place] {
                if (place.network.mounted && !place.path.empty()) {
                    open_tab(place.path, true);
                } else {
                    connect_network_place(place, true, true);
                }
            };
            items.push_back(std::move(open_new_tab));
        }
        if (connecting) {
            MenuItem cancel_item;
            cancel_item.id = "cancel_device";
            cancel_item.label = core::tr("Cancel");
            cancel_item.action = [this, uri = place.network.uri] { cancel_network_connect(uri); };
            items.push_back(std::move(cancel_item));
        } else if (!place.network.needs_rules) {
            MenuItem disconnect;
            disconnect.id = "disconnect_device";
            disconnect.label = core::tr("Disconnect");
            disconnect.enabled = place.network.mounted;
            disconnect.action = [this, place] { unmount_network_place(place); };
            items.push_back(std::move(disconnect));
        }
        std::ranges::move(arrange_items(place), std::back_inserter(items));
        menu_.open(x, y, std::move(items), false);
        return;
    }
    if (place.section == fs::Place::Section::drives && !place.disk.volume.empty() &&
        devices_.mount) {
        ++menu_generation_;
        menu_loaders_.clear();
        std::vector<MenuItem> items;
        const bool file_system = place.disk.volume != place.disk.encrypted;
        MenuItem mount;
        mount.id = place.disk.locked ? "unlock" : "mount";
        mount.label = place.disk.locked ? core::tr("Unlock…") : core::tr("Mount");
        mount.enabled = !place.disk.mounted && file_system;
        mount.action = [this, place] { mount_place(place, false); };
        items.push_back(std::move(mount));
        if (!place.disk.locked) {
            MenuItem unmount;
            unmount.id = "unmount";
            unmount.label = core::tr("Unmount");
            unmount.enabled = place.disk.mounted;
            unmount.action = [this, place] { unmount_place(place); };
            items.push_back(std::move(unmount));
        }
        if (!place.disk.encrypted.empty()) {
            MenuItem lock;
            lock.id = "lock";
            lock.label = core::tr("Lock");
            lock.action = [this, place] { lock_place(place); };
            items.push_back(std::move(lock));
        }
        if (place.disk.ejectable) {
            MenuItem eject;
            eject.id = "eject";
            eject.label = core::tr("Eject");
            eject.separator = true;
            eject.action = [this, place] { eject_place(place); };
            items.push_back(std::move(eject));
        }
        if (place.disk.mounted && !place.path.empty()) {
            MenuItem usage;
            usage.id = "disk_usage";
            usage.label = core::tr("Disk Usage…");
            usage.separator = true;
            usage.action = [this, path = place.path] { open_disk_usage(path); };
            items.push_back(std::move(usage));
        }
        std::ranges::move(arrange_items(place), std::back_inserter(items));
        menu_.open(x, y, std::move(items), false);
        return;
    }
    if (place.section == fs::Place::Section::bookmarks) {
        ++menu_generation_;
        menu_loaders_.clear();
        // Where it stands among the bookmarks shown: the first is not moved up, the last not down.
        std::vector<std::filesystem::path> shown;
        for (const fs::Place& other : places_) {
            if (other.section == fs::Place::Section::bookmarks) {
                shown.push_back(other.path);
            }
        }
        const bool first = !shown.empty() && shown.front() == place.path;
        const bool last = !shown.empty() && shown.back() == place.path;
        std::vector<MenuItem> items;
        MenuItem rename;
        rename.id = "rename_bookmark";
        rename.label = core::tr("Rename…");
        rename.keys = "F2";
        rename.action = [this, path = place.path] { sidebar_.start_rename(path); };
        items.push_back(std::move(rename));
        if (folder_chooser_) {
            MenuItem choose;
            choose.id = "choose_bookmark_folder";
            choose.label = core::tr("Choose Folder…");
            choose.action = [this, path = place.path] {
                folder_chooser_(path, [this, alive = alive_, path](std::filesystem::path chosen) {
                    if (*alive) {
                        repoint_bookmark(path, std::move(chosen));
                    }
                });
            };
            items.push_back(std::move(choose));
        }
        MenuItem up;
        up.id = "move_bookmark_up";
        up.label = core::tr("Move Up");
        up.keys = "Alt+↑";
        up.enabled = !first;
        up.separator = true;
        up.action = [this, path = place.path] { move_bookmark(path, -1); };
        items.push_back(std::move(up));
        MenuItem down;
        down.id = "move_bookmark_down";
        down.label = core::tr("Move Down");
        down.keys = "Alt+↓";
        down.enabled = !last;
        down.action = [this, path = place.path] { move_bookmark(path, 1); };
        items.push_back(std::move(down));
        MenuItem remove;
        remove.id = "remove_bookmark";
        remove.label = core::tr("Remove from Sidebar");
        remove.separator = true;
        remove.action = [this, path = place.path] { remove_from_sidebar(path); };
        items.push_back(std::move(remove));
        menu_.open(x, y, std::move(items), false);
        return;
    }
    if (place.section == fs::Place::Section::network) {
        network_place_menu(place, x, y);
        return;
    }
    std::vector<MenuItem> items;
    if (fs::is_trash(place.path)) {
        MenuItem empty;
        empty.id = "empty_trash";
        empty.label = core::tr("Empty Trash…");
        empty.enabled = trash_full_;
        empty.action = [this] { empty_trash(); };
        items.push_back(std::move(empty));
    } else if (!place.path.empty() && place.disk.mounted && !pick_) {
        MenuItem usage;
        usage.id = "disk_usage";
        usage.label = core::tr("Disk Usage…");
        usage.action = [this, path = place.path] { open_disk_usage(path); };
        items.push_back(std::move(usage));
    }
    std::ranges::move(arrange_items(place), std::back_inserter(items));
    if (items.empty()) {
        return;  // a place without a name has none
    }
    items.front().separator = false;
    ++menu_generation_;
    menu_loaders_.clear();
    menu_.open(x, y, std::move(items), false);
}

void Browser::network_place_menu(const fs::Place& place, float x, float y) {
    ++menu_generation_;
    menu_loaders_.clear();
    std::vector<std::string> shown;
    for (const fs::Place& other : places_) {
        if (other.section == fs::Place::Section::network && other.network.bookmarked) {
            shown.push_back(other.network.uri);
        }
    }
    const bool first = !shown.empty() && shown.front() == place.network.uri;
    const bool last = !shown.empty() && shown.back() == place.network.uri;
    const bool connecting = place.network.connecting || connecting_.contains(place.network.uri);
    std::vector<MenuItem> items;
    MenuItem open_item;
    open_item.id = "open_network";
    open_item.label = core::tr("Open");
    open_item.enabled = !connecting;
    open_item.action = [this, place] { open_place(place); };
    items.push_back(std::move(open_item));
    if (!pick_) {
        MenuItem open_new_tab;
        open_new_tab.id = "open_network_tab";
        open_new_tab.label = core::trn("Open in New Tab", "Open in New Tabs", 1);
        open_new_tab.enabled = !connecting;
        open_new_tab.action = [this, place] {
            if (place.network.mounted && !place.path.empty()) {
                open_tab(place.path, true);
            } else {
                connect_network_place(place, true, true);
            }
        };
        items.push_back(std::move(open_new_tab));
    }
    if (connecting) {
        MenuItem cancel_item;
        cancel_item.id = "cancel_network";
        cancel_item.label = core::tr("Cancel");
        cancel_item.action = [this, uri = place.network.uri] { cancel_network_connect(uri); };
        items.push_back(std::move(cancel_item));
    } else {
        MenuItem disconnect;
        disconnect.id = "disconnect_network";
        disconnect.label = core::tr("Disconnect");
        disconnect.enabled = place.network.mounted;
        disconnect.action = [this, place] { unmount_network_place(place); };
        items.push_back(std::move(disconnect));
    }
    MenuItem copy_addr;
    copy_addr.id = "copy_network_address";
    copy_addr.label = core::tr("Copy Address");
    copy_addr.separator = true;
    copy_addr.action = [this, uri = place.network.uri] {
        copy_text(uri, core::tr("Address copied"));
    };
    items.push_back(std::move(copy_addr));
    if (!place.network.bookmarked) {
        MenuItem add;
        add.id = "add_network_bookmark";
        add.label = core::tr("Add to Sidebar");
        add.separator = true;
        add.action = [this, uri = place.network.uri] { add_network_to_sidebar(uri); };
        items.push_back(std::move(add));
        menu_.open(x, y, std::move(items), false);
        return;
    }
    MenuItem rename;
    rename.id = "rename_network";
    rename.label = core::tr("Rename…");
    rename.keys = "F2";
    rename.action = [this, uri = place.network.uri] { sidebar_.start_rename_network(uri); };
    items.push_back(std::move(rename));
    MenuItem up;
    up.id = "move_network_up";
    up.label = core::tr("Move Up");
    up.keys = "Alt+↑";
    up.enabled = !first;
    up.separator = true;
    up.action = [this, uri = place.network.uri] { move_network_bookmark(uri, -1); };
    items.push_back(std::move(up));
    MenuItem down;
    down.id = "move_network_down";
    down.label = core::tr("Move Down");
    down.keys = "Alt+↓";
    down.enabled = !last;
    down.action = [this, uri = place.network.uri] { move_network_bookmark(uri, 1); };
    items.push_back(std::move(down));
    MenuItem remove;
    remove.id = "remove_network";
    remove.label = core::tr("Remove from Sidebar");
    remove.separator = true;
    remove.action = [this, uri = place.network.uri] { remove_network_from_sidebar(uri); };
    items.push_back(std::move(remove));
    menu_.open(x, y, std::move(items), false);
}

void Browser::set_places(std::vector<fs::Place> places) {
    // A share opened from an address goes from the sidebar once it is disconnected.
    std::erase_if(typed_shares_, [&](const fs::Place& typed) {
        const auto mounted_in = [&typed](const std::vector<fs::Place>& list) {
            return std::ranges::any_of(list, [&typed](const fs::Place& place) {
                return place.network.mounted &&
                       fs::same_network_address(place.network.uri, typed.network.uri);
            });
        };
        const bool gone = mounted_in(places_) && !mounted_in(places);
        if (gone) {
            std::erase_if(places, [&typed](const fs::Place& place) {
                return !place.network.bookmarked && place.network.uri == typed.network.uri;
            });
        }
        return gone;
    });
    // Cancel in-flight mounts and mark open folders disconnected when a USB phone/camera is
    // unplugged before gvfs finishes or emits Unmounted.
    std::vector<std::string> unplugged_connecting;
    for (const auto& [uri, active] : connecting_) {
        if (active.scheme != "mtp" && active.scheme != "gphoto2") {
            continue;
        }
        const bool still_plugged = std::ranges::any_of(places, [&uri](const fs::Place& place) {
            return place.is_gvfs_device() && place.network.uri == uri;
        });
        if (!still_plugged) {
            unplugged_connecting.push_back(uri);
        }
    }

    struct UnpluggedDevice {
        std::filesystem::path mount_point;
        std::string label;
        std::string dbus_id;
        std::string object_path;
    };

    std::vector<UnpluggedDevice> unplugged_mounted;
    for (const fs::Place& prev : places_) {
        if (!prev.is_gvfs_device() || !prev.network.mounted || prev.network.mount_point.empty()) {
            continue;
        }
        const bool still_plugged = std::ranges::any_of(places, [&prev](const fs::Place& place) {
            return place.is_gvfs_device() && place.network.uri == prev.network.uri;
        });
        if (!still_plugged && !unmounting_network_.contains(prev.network.mount_point.string())) {
            unplugged_mounted.push_back({.mount_point = prev.network.mount_point,
                                         .label = prev.label,
                                         .dbus_id = prev.network.dbus_id,
                                         .object_path = prev.network.object_path});
        }
    }
    for (const fs::Place& next : places) {
        if (!next.is_gvfs_device() || !next.network.mounted || next.network.mount_point.empty()) {
            continue;
        }
        const bool was_present = std::ranges::any_of(places_, [&next](const fs::Place& prev) {
            return prev.is_gvfs_device() && prev.network.uri == next.network.uri;
        });
        if (!was_present) {
            unmounting_network_.erase(next.network.mount_point.string());
        }
    }
    const bool changed = places != places_;
    places_ = std::move(places);
    const std::shared_ptr<bool> alive = alive_;
    for (const std::string& uri : unplugged_connecting) {
        const auto it = connecting_.find(uri);
        if (it == connecting_.end()) {
            continue;
        }
        const ActiveNetworkConnect active = std::move(it->second);
        connecting_.erase(it);
        end_auth(active.seq);
        if (network_.cancel_mount && active.mount_id != 0) {
            network_.cancel_mount(active.mount_id);
        }
        if (!*alive) {
            return;
        }
        show_message(core::trf("“{}” was disconnected", active.label), true);
    }
    for (const UnpluggedDevice& gone : unplugged_mounted) {
        unmounting_network_.insert(gone.mount_point.string());
        leave_unplugged_device(gone.mount_point);
        if (!*alive) {
            return;
        }
        show_message(core::trf("“{}” was disconnected", gone.label), true);
    }
    if (passphrase_.is_open() && !passphrase_.is_busy() && !passphrase_.gave_up() &&
        !is_locked_disk(unlock_.volume)) {
        give_up_unlocking();
    }
    show_places();
    sync_network_mounts();
    if (!*alive) {
        return;
    }
    if (changed && !sidebar_follow_.empty()) {
        const std::filesystem::path target = std::exchange(sidebar_follow_, {});
        if (sidebar_.cursor_moves() == sidebar_follow_moves_) {
            const auto& shown = sidebar_.places();
            const auto it = std::ranges::find_if(shown, [&target](const fs::Place& place) {
                return place.section == fs::Place::Section::bookmarks &&
                       place.path.lexically_normal() == target;
            });
            if (it != shown.end()) {
                sidebar_.set_cursor_to(*it);
            }
        }
    }
    for (const UnpluggedDevice& gone : unplugged_mounted) {
        if (!network_.unmount || gone.dbus_id.empty() || gone.object_path.empty()) {
            continue;
        }
        const std::string mp_key = gone.mount_point.string();
        network_.unmount(gone.dbus_id, gone.object_path,
                         [this, alive, mp_key](const NetworkShares::Error& /*error*/) {
                             if (!*alive) {
                                 return;
                             }
                             const bool still_mounted =
                                 network_.mounted_shares &&
                                 std::ranges::any_of(
                                     network_.mounted_shares(),
                                     [&mp_key](const NetworkShares::MountedShare& share) {
                                         return share.mount_point.string() == mp_key;
                                     });
                             if (!still_mounted) {
                                 unmounting_network_.erase(mp_key);
                             }
                         });
        if (!*alive) {
            return;
        }
    }
}

void Browser::set_sidebar_tree(bool on) {
    if (on == (sidebar_.tree() != nullptr)) {
        return;
    }
    if (!on) {
        sidebar_.set_tree(nullptr);
        return;
    }
    auto tree = std::make_unique<FolderTree>(loop_, pool_, watcher_);
    tree->set_fail_handler([this](const std::filesystem::path& folder, std::error_code error) {
        const std::string name =
            folder.has_filename() ? folder.filename().string() : folder.string();
        if (error) {
            show_message(core::trf("“{}” could not be read: {}", name, error.message()), true);
        } else {
            show_message(core::trf("“{}” leads back to a folder above it", name), false);
        }
    });
    sidebar_.set_tree(std::move(tree));
}

void Browser::show_places() {
    std::vector<fs::Place> places = places_;
    for (fs::Place& place : places) {
        if (fs::is_trash(place.path)) {
            place.icon = trash_full_ ? "trash-filled" : "trash";
        }
        if (!place.network.uri.empty() && connecting_.contains(place.network.uri)) {
            place.network.connecting = true;
        }
    }
    // config.toml's [sidebar] decides what is shown and in which order; the menu's order goes
    // over that order, and what the menu hid is left out (issue #54).
    std::vector<fs::Place> shown = fs::arrange_places(std::move(places), sidebar_rules_);
    shown = fs::arrange_places(std::move(shown), {.places_order = sidebar_menu_.places_order,
                                                  .places_hidden = {},
                                                  .drives_order = sidebar_menu_.drives_order,
                                                  .drives_hidden = {}});
    std::erase_if(shown, [this](const fs::Place& place) { return hidden_by_menu(place); });
    sidebar_.set_places(std::move(shown));
    refresh_disk_usage();
}

void Browser::refresh_disk_usage() {
    if (sidebar_space_running_) {
        sidebar_space_again_ = true;
        return;
    }
    std::vector<std::filesystem::path> mounts;
    for (const fs::Place& place : sidebar_.places()) {
        if (place.disk.mounted && !place.path.empty() && !place.is_gvfs_device() &&
            place.section == fs::Place::Section::drives) {
            mounts.push_back(place.path);
        }
    }
    if (mounts.empty()) {
        sidebar_.set_disk_usage({});
        return;
    }
    sidebar_space_running_ = true;
    sidebar_space_again_ = false;
    sidebar_space_job_ = pool_.submit(
        core::Priority::prefetch,
        [mounts = std::move(mounts),
         mountinfo_path = place_sources_.mountinfo](const core::CancelToken& token) {
            const std::string mountinfo = fs::read_proc_file(mountinfo_path);
            std::map<std::filesystem::path, float> usage;
            for (const std::filesystem::path& path : mounts) {
                if (token.cancelled()) {
                    break;
                }
                const std::string type = fs::mount_type_at(mountinfo, path);
                if (type == "autofs" || fs::is_remote_mount_type(type)) {
                    continue;
                }
                struct statvfs info{};
                if (::statvfs(path.c_str(), &info) != 0 || info.f_blocks == 0) {
                    continue;
                }
                // Used / (used + available to non-root), matching df's percentage.
                const std::uint64_t used =
                    info.f_blocks >= info.f_bfree ? info.f_blocks - info.f_bfree : 0;
                const std::uint64_t usable = used + info.f_bavail;
                if (usable == 0) {
                    continue;
                }
                const float fraction =
                    static_cast<float>(static_cast<double>(used) / static_cast<double>(usable));
                usage.emplace(path, std::clamp(fraction, 0.0F, 1.0F));
            }
            return usage;
        },
        [this, alive = alive_](std::map<std::filesystem::path, float> usage) {
            if (!*alive) {
                return;
            }
            sidebar_space_running_ = false;
            sidebar_.set_disk_usage(std::move(usage));
            if (sidebar_space_again_) {
                sidebar_space_again_ = false;
                refresh_disk_usage();
            }
        });
}

bool Browser::hidden_by_menu(const fs::Place& place) const {
    const std::string name = sidebar_name(place);
    const std::vector<std::string>& hidden = place.section == fs::Place::Section::drives
                                                 ? sidebar_menu_.drives_hidden
                                                 : sidebar_menu_.places_hidden;
    return !name.empty() && std::ranges::find(hidden, name) != hidden.end();
}

std::string Browser::sidebar_name(const fs::Place& place) {
    std::string name;
    if (place.section == fs::Place::Section::places || !place.key.empty()) {
        name = place.key;
    } else if (place.section == fs::Place::Section::drives) {
        name = !place.disk.uuid.empty() ? place.disk.uuid : place.path.string();
    }
    return core::valid_utf8(name) ? name : std::string{};  // state.toml could not keep it
}

void Browser::move_place(const fs::Place& place, int step) {
    if (place.section == fs::Place::Section::bookmarks) {
        move_bookmark(place.path, step);
        return;
    }
    if (place.section == fs::Place::Section::network) {
        if (place.network.bookmarked) {
            move_network_bookmark(place.network.uri, step);
        }
        return;
    }
    const std::string name = sidebar_name(place);
    if (name.empty() || pick_) {
        return;
    }
    const bool drives = place.section == fs::Place::Section::drives;
    std::vector<std::string> visible;
    for (const fs::Place& shown : sidebar_.places()) {
        std::string each = shown.section == place.section ? sidebar_name(shown) : std::string{};
        if (!each.empty() && std::ranges::find(visible, each) == visible.end()) {
            visible.push_back(std::move(each));
        }
    }
    if (std::ranges::find(visible, name) == visible.end()) {
        return;
    }
    // The order so far: the menu's, or else the section as config.toml arranges it (what the
    // menu hid included) and then the rest of config.toml's order (disks away). Each one named
    // as sidebar_name() names what is listed, so a place hidden or a disk away keeps its slot.
    std::vector<std::string>& menu_order =
        drives ? sidebar_menu_.drives_order : sidebar_menu_.places_order;
    std::vector<std::string> before = menu_order;
    if (before.empty()) {
        for (const fs::Place& each : fs::arrange_places(places_, sidebar_rules_)) {
            if (each.section == place.section && !sidebar_name(each).empty()) {
                before.push_back(sidebar_name(each));
            }
        }
        std::ranges::copy(drives ? sidebar_rules_.drives_order : sidebar_rules_.places_order,
                          std::back_inserter(before));
    }
    std::vector<std::string> order;
    for (const std::string& each : before) {
        const auto listed = std::ranges::find_if(places_, [&](const fs::Place& other) {
            return other.section == place.section && fs::names_place(other, each);
        });
        std::string kept = listed != places_.end() ? sidebar_name(*listed) : each;
        if (!kept.empty() && std::ranges::find(order, kept) == order.end()) {
            order.push_back(std::move(kept));
        }
    }
    for (const std::string& each : visible) {
        if (std::ranges::find(order, each) == order.end()) {
            order.push_back(each);
        }
    }
    // One step among those shown.
    const auto from = std::ranges::find(order, name) - order.begin();
    auto to = from + step;
    while (to >= 0 && to < std::ssize(order) &&
           std::ranges::find(visible, order[static_cast<std::size_t>(to)]) == visible.end()) {
        to += step;
    }
    if (to < 0 || to >= std::ssize(order)) {
        return;
    }
    // Moved next to that one, past the hidden ones between them, which keep their order.
    const auto at = order.begin();
    if (step < 0) {
        std::rotate(at + to, at + from, at + from + 1);
    } else {
        std::rotate(at + from, at + from + 1, at + to + 1);
    }
    if (order.size() > State::kMaxSidebarNames) {
        order.resize(State::kMaxSidebarNames);  // as state.toml keeps it
    }
    menu_order = std::move(order);
    show_places();
    sidebar_.set_cursor_to(place);
}

void Browser::hide_place(const fs::Place& place) {
    const std::string name = sidebar_name(place);
    if (name.empty() || pick_) {
        return;
    }
    std::vector<std::string>& hidden = place.section == fs::Place::Section::drives
                                           ? sidebar_menu_.drives_hidden
                                           : sidebar_menu_.places_hidden;
    if (std::ranges::find(hidden, name) == hidden.end()) {
        if (hidden.size() >= State::kMaxSidebarNames) {
            show_message(
                core::trf("The menu hides at most {} places in a section", State::kMaxSidebarNames),
                true);
            return;
        }
        hidden.push_back(name);  // left in the order: shown again, it comes back where it was
    }
    show_places();
    show_message(
        core::trf("“{}” hidden: Ctrl+K, Show in Sidebar brings it back", place_label(place)),
        false);
}

void Browser::show_in_sidebar(const std::string& name) {
    const std::size_t before =
        sidebar_menu_.places_hidden.size() + sidebar_menu_.drives_hidden.size();
    std::erase(sidebar_menu_.places_hidden, name);
    std::erase(sidebar_menu_.drives_hidden, name);
    if (sidebar_menu_.places_hidden.size() + sidebar_menu_.drives_hidden.size() == before) {
        return;
    }
    show_places();
    const auto named = [&name](const fs::Place& place) { return sidebar_name(place) == name; };
    const auto there = std::ranges::find_if(places_, named);
    if (there != places_.end() && std::ranges::none_of(sidebar_.places(), named)) {
        show_message(
            core::trf("“{}” stays hidden: config.toml's [sidebar] hides it", place_label(*there)),
            false);
    }
}

void Browser::reset_sidebar_order() {
    sidebar_menu_.places_order.clear();
    sidebar_menu_.drives_order.clear();
    show_places();
}

std::vector<MenuItem> Browser::arrange_items(const fs::Place& place) {
    const std::string name = sidebar_name(place);
    if (name.empty() || pick_) {
        return {};  // the file chooser shows Nordend's arrangement, and leaves it alone
    }
    std::vector<std::string> shown;
    for (const fs::Place& other : sidebar_.places()) {
        if (other.section == place.section && !sidebar_name(other).empty()) {
            shown.push_back(sidebar_name(other));
        }
    }
    std::vector<MenuItem> items;
    MenuItem up;
    up.id = "move_place_up";
    up.label = core::tr("Move Up");
    up.keys = "Alt+↑";
    up.enabled = !shown.empty() && shown.front() != name;
    up.separator = true;
    up.action = [this, place] { move_place(place, -1); };
    items.push_back(std::move(up));
    MenuItem down;
    down.id = "move_place_down";
    down.label = core::tr("Move Down");
    down.keys = "Alt+↓";
    down.enabled = !shown.empty() && shown.back() != name;
    down.action = [this, place] { move_place(place, 1); };
    items.push_back(std::move(down));
    MenuItem hide;
    hide.id = "hide_place";
    hide.label = core::tr("Hide from Sidebar");
    hide.separator = true;
    hide.action = [this, place] { hide_place(place); };
    items.push_back(std::move(hide));
    return items;
}

void Browser::set_sidebar_menu(fs::SidebarRules menu) {
    sidebar_menu_ = std::move(menu);
    show_places();
}

void Browser::set_sidebar_rules(fs::SidebarRules rules) {
    if (rules != sidebar_rules_) {
        sidebar_rules_ = std::move(rules);
        show_places();
    }
}

namespace {

constexpr fs::TransferId kExtractBatchIdBit = std::uint64_t{1} << 63U;
constexpr fs::TransferId kRetryBatchIdBit = std::uint64_t{1} << 62U;

std::vector<fs::PlacedItem> retry_items_of(const fs::TransferRequest& request) {
    std::vector<fs::PlacedItem> items;
    items.reserve(request.names.size());
    for (const std::string& name : request.names) {
        std::filesystem::path from = (request.source / name).lexically_normal();
        if (!from.has_filename() && from != from.root_path()) {
            from = from.parent_path();
        }
        const std::string from_name = from.filename().string();
        if (from_name.empty()) {
            continue;
        }
        const auto renamed = request.new_names.find(from_name);
        const std::string& to_name =
            renamed != request.new_names.end() ? renamed->second : from_name;
        items.push_back({.from = std::move(from), .to = request.destination / to_name});
    }
    return items;
}

FinishedOperation finished_operation(std::string title, const fs::TransferResult& result) {
    FinishedOperation finished{.title = std::move(title), .status = {}, .error = false};
    if (!result.refused.empty()) {
        finished.status = result.refused;
        finished.error = true;
    } else if (result.cancelled) {
        finished.status =
            result.background_cleanup
                ? core::tr("Cancelled; server still receiving file, will remove when finished")
                : core::tr("Cancelled");
    } else if (!result.errors.empty()) {
        finished.status = result.errors.front();
        finished.error = true;
    } else if (!result.warnings.empty()) {
        finished.status = result.warnings.front();
        finished.error = true;
    } else {
        finished.status = core::tr("Done");
    }
    return finished;
}

std::pair<std::string, bool> transfer_done_message(const fs::TransferRequest& request,
                                                   const fs::TransferResult& result) {
    const bool copy = request.kind == fs::TransferKind::copy;
    const bool extract = request.from_archive;
    const std::size_t files = result.files_done;
    std::string message;
    bool problem = false;
    if (!result.refused.empty()) {
        message = result.refused;
        problem = true;
    } else if (result.cancelled && extract) {
        message = core::tr("Stopped: nothing extracted");
    } else if (result.cancelled && result.background_cleanup) {
        message =
            files == 0
                ? std::string{core::tr("Stopped; the server is still receiving the file, which "
                                       "will be removed when it finishes")}
                : core::trnf(
                      "Stopped: {} file copied so far; the server is still receiving the "
                      "current file, which will be removed when it finishes",
                      "Stopped: {} files copied so far; the server is still receiving the "
                      "current file, which will be removed when it finishes",
                      files, files);
    } else if (result.cancelled) {
        message = copy ? core::trnf("Stopped: {} file copied so far",
                                    "Stopped: {} files copied so far", files, files)
                       : core::trnf("Stopped: {} file moved so far",
                                    "Stopped: {} files moved so far", files, files);
    } else if (!result.errors.empty()) {
        message = core::trf("{}; {} could not be: {}", transferred(extract, !copy, files),
                            result.errors.size(), result.errors.front());
        problem = true;
    } else if (result.placed.empty()) {
        message = core::tr("Nothing to do: every name was skipped");
    } else if (result.bytes_done > 0) {
        message = core::trf("{} ({})", transferred(extract, !copy, files),
                            format_size(result.bytes_done));
    } else {
        message = transferred(extract, !copy, files);
    }
    if (result.renamed > 0) {
        message = core::trnf("{} · {} name changed to one the disk accepts",
                             "{} · {} names changed to ones the disk accepts", result.renamed,
                             message, result.renamed);
    }
    if (!result.warnings.empty()) {
        message = result.warnings.size() == 1
                      ? core::trf("{}; {}", message, result.warnings.front())
                      : core::trnf("{}; {} ({} more to check)", "{}; {} ({} more to check)",
                                   result.warnings.size() - 1, message, result.warnings.front(),
                                   result.warnings.size() - 1);
        problem = true;
    }
    return {std::move(message), problem};
}

}  // namespace

std::size_t Browser::pending_extract_archives() const noexcept {
    std::size_t count = 0;
    for (const auto& [id, batch] : batches_) {
        if (!batch.extract || batch.extract->stopped) {
            continue;
        }
        count += batch.extract->archives.size() - batch.extract->next;
        if (batch.extract->listing) {
            ++count;
        }
    }
    return count;
}

std::size_t Browser::pending_retry_series() const noexcept {
    std::size_t count = 0;
    for (const auto& [id, batch] : batches_) {
        if (!batch.retry || batch.retry->stopped || batch.retry->current_transfer) {
            continue;
        }
        if (batch.retry->preparing || batch.retry->next < batch.retry->requests.size()) {
            ++count;
        }
    }
    return count;
}

bool Browser::retry_in_progress(std::uint64_t batch) const noexcept {
    if (batch == 0) {
        return false;
    }
    return std::ranges::any_of(batches_, [batch](const auto& entry) {
        return entry.second.retry && entry.second.retry->retry_of == batch;
    });
}

std::size_t Browser::transfers_pending() const noexcept {
    return transfers_.pending() + pending_extract_archives() + pending_retry_series();
}

void Browser::stop_retry_batch(std::uint64_t batch_id) {
    const auto it = batches_.find(batch_id);
    if (it == batches_.end() || !it->second.retry) {
        return;
    }
    RetrySeries& series = *it->second.retry;
    if (series.stopped) {
        return;
    }
    series.stopped = true;
    if (series.current_transfer) {
        const fs::TransferId id = *series.current_transfer;
        if (active_transfer_ && *active_transfer_ == id) {
            conflict_.close();
            if (unpack_question_) {
                confirm_.close(*std::exchange(unpack_question_, std::nullopt));
            }
        }
        transfers_.cancel(id);
        update_transfer_bar();
        sync_operations();
        sync_quit_confirm();
        return;
    }
    series.preparing = false;
    if (--it->second.pending == 0) {
        finish_batch(it);
    }
}

void Browser::stop_extract_batch(std::uint64_t batch_id) {
    const auto it = batches_.find(batch_id);
    if (it == batches_.end() || !it->second.extract) {
        return;
    }
    ExtractSeries& series = *it->second.extract;
    if (series.stopped) {
        return;
    }
    series.stopped = true;
    series.list_cancel.cancel();
    if (series.current_transfer) {
        const fs::TransferId id = *series.current_transfer;
        if (active_transfer_ && *active_transfer_ == id) {
            conflict_.close();
            if (unpack_question_) {
                confirm_.close(*std::exchange(unpack_question_, std::nullopt));
            }
        }
        transfers_.cancel(id);
        update_transfer_bar();
        sync_operations();
        sync_quit_confirm();
        return;
    }
    series.listing = false;
    if (--it->second.pending == 0) {
        finish_batch(it);
    }
}

void Browser::cancel_transfer() {
    if (active_transfer_) {
        if (const auto it = std::ranges::find(submitted_, *active_transfer_, &Submitted::id);
            it != submitted_.end()) {
            if (const auto batch = batches_.find(it->batch); batch != batches_.end()) {
                if (batch->second.extract) {
                    stop_extract_batch(it->batch);
                    return;
                }
                if (batch->second.retry) {
                    stop_retry_batch(it->batch);
                    return;
                }
            }
        }
        conflict_.close();
        if (unpack_question_) {
            confirm_.close(*std::exchange(unpack_question_, std::nullopt));
        }
        transfers_.cancel();
        return;
    }
    for (const auto& [batch_id, batch] : batches_) {
        if (batch.extract && !batch.extract->stopped) {
            stop_extract_batch(batch_id);
            return;
        }
        if (batch.retry && !batch.retry->stopped) {
            stop_retry_batch(batch_id);
            return;
        }
    }
    transfers_.cancel();
    conflict_.close();
}

void Browser::cancel_transfer(fs::TransferId id) {
    if ((id & kExtractBatchIdBit) != 0) {
        stop_extract_batch(id & ~kExtractBatchIdBit);
        return;
    }
    if ((id & kRetryBatchIdBit) != 0) {
        stop_retry_batch(id & ~kRetryBatchIdBit);
        return;
    }
    if (const auto it = std::ranges::find(submitted_, id, &Submitted::id); it != submitted_.end()) {
        if (const auto batch = batches_.find(it->batch); batch != batches_.end()) {
            if (batch->second.extract) {
                stop_extract_batch(it->batch);
                return;
            }
            if (batch->second.retry) {
                stop_retry_batch(it->batch);
                return;
            }
        }
    }
    if (active_transfer_ && *active_transfer_ == id) {
        conflict_.close();
        if (unpack_question_) {
            confirm_.close(*std::exchange(unpack_question_, std::nullopt));
        }
    }
    transfers_.cancel(id);
}

void Browser::toggle_pause_transfer() {
    if (transfers_.pending() == 0) {
        return;
    }
    transfers_.toggle_pause();
    if (!transfers_.paused()) {
        copy_started_.reset();  // pause time does not count in the transfer rate
    }
    update_transfer_bar();
    sync_operations();
    sync_quit_confirm();
}

void Browser::open_operations() {
    menu_.close();
    palette_.close();
    shortcuts_.close();
    settings_.close();
    disk_usage_panel_.close();
    sync_operations();
    operations_panel_.open();
}

std::string Browser::transfer_summary() const {
    const std::size_t pending = transfers_pending();
    if (pending == 0) {
        return {};
    }
    const bool paused = transfers_.paused();
    std::string text = active_detail_;
    if (text.empty() && active_transfer_) {
        if (const auto it = std::ranges::find(submitted_, *active_transfer_, &Submitted::id);
            it != submitted_.end()) {
            text = it->title;
        }
    }
    if (text.empty() && !submitted_.empty()) {
        text = submitted_.front().title;
    }
    if (text.empty() && pending_extract_archives() > 0) {
        text = std::string{core::tr("Getting ready to extract…")};
    }
    if (text.empty()) {
        for (const auto& [id, batch] : batches_) {
            if (batch.retry && !batch.retry->stopped && !batch.retry->current_transfer &&
                (batch.retry->preparing || batch.retry->next < batch.retry->requests.size())) {
                text = batch.retry->title;
                break;
            }
        }
    }
    if (paused && transfers_.pending() > 0) {
        if (active_uploading_) {
            text = text.empty() ? std::string{core::tr("Pausing after current file")}
                                : core::trf("Pausing after current file · {}", text);
        } else {
            text = text.empty() ? std::string{core::tr("Paused")} : core::trf("Paused · {}", text);
        }
    }
    if (pending > 1) {
        text += core::trf(" · {} more waiting", pending - 1);
    }
    return text;
}

void Browser::set_network_shares(NetworkShares shares) {
    if (network_.set_cleanups_changed) {
        network_.set_cleanups_changed({});
    }
    network_ = std::move(shares);
    mounted_network_shares_.clear();
    sync_network_mounts();
    transfers_.set_upload_handler(network_.upload);
    if (network_.set_cleanups_changed) {
        network_.set_cleanups_changed([this, alive = alive_] {
            if (*alive) {
                sync_quit_confirm();
            }
        });
    }
}

void Browser::set_initial_transfer_detail(std::string text) {
    if (!active_detail_.empty()) {
        return;
    }
    active_detail_ = std::move(text);
    active_fraction_ = -1.0F;
    update_transfer_bar();
    sync_operations();
    sync_quit_confirm();
}

void Browser::update_transfer_bar() {
    if (transfers_pending() == 0) {
        status_bar_.set_transfer(std::nullopt);
        return;
    }
    status_bar_.set_transfer(TransferStatus{
        .text = transfer_summary(),
        .fraction = transfers_.pending() > 0 ? active_fraction_ : -1.0F,
        .paused = transfers_.pending() > 0 && transfers_.paused(),
    });
}

void Browser::request_quit() { confirm_exit(quit_); }

std::size_t Browser::pending_cleanups() const {
    return network_.pending_cleanups ? network_.pending_cleanups() : 0;
}

void Browser::confirm_exit(std::function<void()> action) {
    const std::size_t count = transfers_pending();
    const std::size_t cleanups = pending_cleanups();
    if (count == 0 && cleanups == 0 && lock_pending_.empty()) {
        pending_exit_ = nullptr;
        quit_confirm_.close();
        cancel_all_network_connects();
        if (action) {
            action();
        }
        return;
    }
    if (quit_confirm_.is_open()) {
        return;
    }
    pending_exit_ = std::move(action);
    std::string note;
    if (!lock_pending_.empty()) {
        note = core::tr("If you quit now, the disk may stay unlocked.");
    } else if (count == 0 && cleanups > 0) {
        note = core::trn("If you quit now, the unfinished temporary file may stay on the server.",
                         "If you quit now, unfinished temporary files may stay on the server.",
                         cleanups);
    } else if (active_uploading_ || cleanups > 0) {
        note = core::tr(
            "Files already done stay where they went; an unfinished temporary file may stay on "
            "the server.");
    } else {
        note =
            core::tr("Files already done stay where they went; the one in progress is not kept.");
    }
    quit_confirm_.open(
        quit_title(), quit_detail(),
        std::string{count > 0 ? core::tr("Stop and Quit") : core::tr("Quit")},
        [this](bool confirmed) {
            std::function<void()> exit = std::exchange(pending_exit_, nullptr);
            if (!confirmed) {
                return;
            }
            conflict_.close();
            erase_.reset();
            confirm_.close();
            cancel_all_network_connects();
            for (auto& [id, batch] : batches_) {
                if (batch.extract) {
                    batch.extract->stopped = true;
                    batch.extract->list_cancel.cancel();
                }
                if (batch.retry) {
                    batch.retry->stopped = true;
                }
            }
            transfers_.cancel_all();
            if (network_.abandon_cleanups) {
                network_.abandon_cleanups();
            }
            if (exit) {
                exit();
            }
        },
        std::move(note), ConfirmDialog::Default::cancel);
}

std::string Browser::quit_title() const {
    const std::size_t count = transfers_pending();
    if (count > 0) {
        return core::trnf("Stop the transfer and quit?", "Stop {} transfers and quit?", count,
                          count);
    }
    const std::size_t cleanups = pending_cleanups();
    if (cleanups > 0) {
        return core::trnf("Quit while a cancelled upload is being cleaned up?",
                          "Quit while {} cancelled uploads are being cleaned up?", cleanups,
                          cleanups);
    }
    return std::string{core::tr("Quit while a disk is being unlocked or locked?")};
}

std::string Browser::quit_detail() const {
    if (transfers_pending() > 0) {
        return transfer_summary();
    }
    const std::size_t cleanups = pending_cleanups();
    if (cleanups > 0) {
        return core::trnf(
            "The server is still receiving {} cancelled file, which will be removed when it "
            "finishes.",
            "The server is still receiving {} cancelled files, which will be removed when they "
            "finish.",
            cleanups, cleanups);
    }
    return {};
}

void Browser::sync_quit_confirm() {
    if (!quit_confirm_.is_open()) {
        return;
    }
    if (transfers_pending() == 0 && pending_cleanups() == 0 && lock_pending_.empty()) {
        std::function<void()> exit = std::exchange(pending_exit_, nullptr);
        quit_confirm_.close();
        if (exit) {
            exit();
        }
        return;
    }
    quit_confirm_.set_title(quit_title());
    quit_confirm_.set_detail(quit_detail());
}

void Browser::sync_operations() {
    OperationsSnapshot snapshot;
    const bool paused = transfers_.paused();
    for (const Submitted& entry : submitted_) {
        if (active_transfer_ && entry.id == *active_transfer_) {
            std::string detail = active_detail_;
            if (paused) {
                if (active_uploading_) {
                    detail = detail.empty() ? std::string{core::tr("Pausing after current file")}
                                            : core::trf("Pausing after current file · {}", detail);
                } else {
                    detail = detail.empty() ? std::string{core::tr("Paused")}
                                            : core::trf("Paused · {}", detail);
                }
            }
            snapshot.active = ActiveOperation{.id = entry.id,
                                              .title = entry.title,
                                              .detail = std::move(detail),
                                              .fraction = active_fraction_,
                                              .paused = paused};
        } else {
            snapshot.queued.push_back({.id = entry.id, .title = entry.title});
        }
    }
    for (const auto& [batch_id, batch] : batches_) {
        if (batch.extract && !batch.extract->stopped) {
            const ExtractSeries& series = *batch.extract;
            const fs::TransferId synth_id = kExtractBatchIdBit | batch_id;
            if (series.listing && series.next > 0) {
                std::string title = core::trf("Extracting “{}”",
                                              series.archives[series.next - 1].filename().string());
                if (!snapshot.active) {
                    snapshot.active = ActiveOperation{
                        .id = synth_id,
                        .title = std::move(title),
                        .detail = std::string{core::tr("Getting ready to extract…")},
                        .fraction = -1.0F,
                        .paused = false};
                } else {
                    snapshot.queued.push_back({.id = synth_id, .title = std::move(title)});
                }
            }
            for (std::size_t i = series.next; i < series.archives.size(); ++i) {
                snapshot.queued.push_back(
                    {.id = synth_id,
                     .title =
                         core::trf("Extracting “{}”", series.archives[i].filename().string())});
            }
        }
        if (batch.retry && !batch.retry->stopped && !batch.retry->current_transfer &&
            (batch.retry->preparing || batch.retry->next < batch.retry->requests.size())) {
            const RetrySeries& series = *batch.retry;
            const fs::TransferId synth_id = kRetryBatchIdBit | batch_id;
            if (!snapshot.active) {
                snapshot.active = ActiveOperation{
                    .id = synth_id,
                    .title = series.title,
                    .detail =
                        getting_ready(false, series.source->request.kind == fs::TransferKind::move),
                    .fraction = -1.0F,
                    .paused = false};
            } else {
                snapshot.queued.push_back({.id = synth_id, .title = series.title});
            }
        }
    }
    snapshot.recent.reserve(recent_operations_.size());
    for (const RecentOperation& entry : recent_operations_) {
        snapshot.recent.push_back(entry.shown);
    }
    operations_panel_.set_snapshot(std::move(snapshot));
}

void Browser::ask(const fs::Conflict& conflict, std::function<void(fs::Resolution)> answer) {
    if (!conflict.question.empty()) {
        // An archive that unpacks to far more than it weighs: asked, never remembered.
        copy_started_.reset();
        unpack_question_ = confirm_.open(
            core::trf("Extract “{}”?", conflict.name), conflict.question, core::tr("Extract"),
            [this, answer = std::move(answer)](bool confirmed) {
                unpack_question_.reset();
                answer(confirmed ? fs::Resolution::replace : fs::Resolution::cancel);
            },
            core::tr("Archives made to fill a disk look like this; Shift+Esc stops it."));
        if (!confirm_asks()) {
            show_message(core::tr("A file operation waits for your answer"), false);
        }
        return;
    }
    if (for_the_rest_ &&
        (*for_the_rest_ != fs::Resolution::replace ||
         (conflict.directory == conflict.target_directory &&
          conflict.directory == for_the_rest_folder_ && (!conflict.directory || conflict.merge) &&
          (conflict.directory || conflict.kept || !for_the_rest_kept_) &&
          (!conflict.leaves_empty || for_the_rest_empty_)))) {
        answer(*for_the_rest_);
        return;
    }
    copy_started_.reset();  // the time spent on the question does not count in the rate
    if (const Clock::time_point now = Clock::now(); now - answered_at_ >= kCardPause) {
        card_shown_at_ = now;
    }
    conflict_.open(
        conflict, conflict.destination.filename().string(),
        [this, folder = conflict.directory, kept = conflict.kept, empty = conflict.leaves_empty,
         answer = std::move(answer)](fs::Resolution resolution, bool rest) {
            answered_at_ = Clock::now();
            if (rest) {
                for_the_rest_ = resolution;
                for_the_rest_folder_ = folder;
                for_the_rest_kept_ = kept;
                for_the_rest_empty_ = empty;
            }
            answer(resolution);
        });
    if (!conflict_asks()) {
        show_message(core::tr("A file operation waits for your answer"), false);
    }
}

namespace {

// "8 s", "2 min", "1 h 5 min".
std::string format_duration(double seconds) {
    const long whole = std::lround(seconds);
    if (whole < 60) {
        return core::trf("{} s", std::max(whole, 1L));
    }
    if (whole < 3600) {
        return core::trf("{} min", (whole + 30) / 60);
    }
    return core::trf("{} h {} min", whole / 3600, (whole % 3600) / 60);
}

}  // namespace

void Browser::transfer_progress(fs::TransferId id, const fs::TransferRequest& request,
                                const fs::TransferProgress& progress) {
    active_transfer_ = id;
    const bool copy = request.kind == fs::TransferKind::copy;
    const std::size_t items = request.names.size();
    TransferStatus status;
    if (request.kind == fs::TransferKind::restore || request.kind == fs::TransferKind::swap) {
        status.fraction = progress.files_total > 0 ? static_cast<float>(progress.files_done) /
                                                         static_cast<float>(progress.files_total)
                                                   : -1.0F;
        status.text =
            core::trf("Restoring {} of {} items", progress.files_done, progress.files_total);
    } else if (request.kind == fs::TransferKind::trash) {
        status.fraction = progress.files_total > 0 ? static_cast<float>(progress.files_done) /
                                                         static_cast<float>(progress.files_total)
                                                   : -1.0F;
        status.text = core::trf("Moving {} of {} items to the trash", progress.files_done,
                                progress.files_total);
    } else if (request.kind == fs::TransferKind::erase ||
               request.kind == fs::TransferKind::empty_trash) {
        const bool emptying = request.kind == fs::TransferKind::empty_trash;
        if (progress.preparing) {
            status.text = emptying ? core::tr("Getting ready to empty the trash…")
                                   : core::tr("Getting ready to delete…");
        } else {
            status.fraction = progress.files_total > 0
                                  ? static_cast<float>(progress.files_done) /
                                        static_cast<float>(progress.files_total)
                                  : -1.0F;
            status.text = emptying ? core::trf("Emptying the trash: {} of {} files and folders",
                                               progress.files_done, progress.files_total)
                                   : core::trf("Deleting {} of {} files and folders",
                                               progress.files_done, progress.files_total);
        }
    } else if (request.kind == fs::TransferKind::compress) {
        status.fraction = progress.bytes_total > 0
                              ? static_cast<float>(static_cast<double>(progress.bytes_done) /
                                                   static_cast<double>(progress.bytes_total))
                              : -1.0F;
        status.text =
            progress.preparing
                ? core::trnf("Getting ready to compress {} item…",
                             "Getting ready to compress {} items…", items, items)
                : core::trnf("Compressing {} file into “{}” · {} of {}",
                             "Compressing {} files into “{}” · {} of {}", progress.files_total,
                             progress.files_total, request.archive_name,
                             format_size(progress.bytes_done), format_size(progress.bytes_total));
    } else if (request.kind == fs::TransferKind::link) {
        status.fraction = progress.files_total > 0 ? static_cast<float>(progress.files_done) /
                                                         static_cast<float>(progress.files_total)
                                                   : -1.0F;
        status.text = core::trf("Making {} of {} links", progress.files_done, progress.files_total);
    } else if (progress.preparing) {
        status.text = getting_ready_for(request.from_archive, !copy, items);
    } else if (progress.bytes_total > 0) {
        const auto now = std::chrono::steady_clock::now();
        if (!copy_started_) {
            copy_started_ = RateStart{.time = now, .bytes = progress.bytes_done};
        }
        status.fraction = static_cast<float>(static_cast<double>(progress.bytes_done) /
                                             static_cast<double>(progress.bytes_total));
        status.text =
            transfer_running(request.from_archive, !copy, progress.files_total,
                             format_size(progress.bytes_done), format_size(progress.bytes_total));
        const double seconds = std::chrono::duration<double>(now - copy_started_->time).count();
        if (seconds >= 1.0 && progress.bytes_done > copy_started_->bytes) {
            const double rate =
                static_cast<double>(progress.bytes_done - copy_started_->bytes) / seconds;
            status.text += core::trf(
                " · {}/s · {} left", format_size(static_cast<std::uint64_t>(rate)),
                format_duration(static_cast<double>(progress.bytes_total - progress.bytes_done) /
                                rate));
        }
    } else {
        status.fraction = progress.files_total > 0 ? static_cast<float>(progress.files_done) /
                                                         static_cast<float>(progress.files_total)
                                                   : -1.0F;
        status.text = core::trf("Moving {} of {} items", progress.files_done, progress.files_total);
    }
    active_detail_ = status.text;
    active_fraction_ = status.fraction;
    active_uploading_ = progress.uploading;
    update_transfer_bar();
    if (operations_panel_.is_open()) {
        sync_operations();
    }
    sync_quit_confirm();
}

void Browser::push_recent_operation(RecentOperation recent) {
    recent_operations_.push_front(std::move(recent));
    if (recent_operations_.size() > kMaxRecentOperations) {
        recent_operations_.pop_back();
    }
}

void Browser::push_recent_operation(FinishedOperation finished) {
    push_recent_operation(RecentOperation{.shown = std::move(finished)});
}

void Browser::remember_finished(std::string title, const fs::TransferRequest& request,
                                const fs::TransferResult& result, std::uint64_t batch,
                                bool allow_retry, std::optional<std::uint64_t> empty_clipboard) {
    FinishedOperation shown = finished_operation(std::move(title), result);
    std::shared_ptr<const RetryOperation> retry;
    const bool retryable_kind =
        allow_retry &&
        (request.kind == fs::TransferKind::copy || request.kind == fs::TransferKind::move) &&
        !request.undo && !request.from_archive && request.kept.empty() && !result.cancelled;
    if (retryable_kind && !result.failed.empty()) {
        shown.retry_id = ++retry_ids_;
        shown.retry_count = result.failed.size();
        retry = std::make_shared<const RetryOperation>(RetryOperation{
            .request = request, .failed = result.failed, .empty_clipboard = empty_clipboard});
    }
    push_recent_operation({.shown = std::move(shown), .batch = batch, .retry = std::move(retry)});
}

std::optional<std::uint64_t> Browser::latest_retryable_operation() const noexcept {
    for (const RecentOperation& entry : recent_operations_) {
        if (entry.retry && entry.shown.retry_id != 0) {
            return entry.shown.retry_id;
        }
    }
    return std::nullopt;
}

void Browser::clear_retry_for_batch(std::uint64_t batch) {
    if (batch == 0) {
        return;
    }
    bool changed = false;
    for (RecentOperation& entry : recent_operations_) {
        if (entry.retry && entry.batch == batch) {
            entry.retry.reset();
            entry.shown.retry_id = 0;
            entry.shown.retry_count = 0;
            changed = true;
        }
    }
    if (changed) {
        sync_operations();
    }
}

void Browser::retry_operation(std::uint64_t id) {
    if (id == 0) {
        return;
    }
    RecentOperation* found = nullptr;
    for (RecentOperation& entry : recent_operations_) {
        if (entry.retry && entry.shown.retry_id == id) {
            found = &entry;
            break;
        }
    }
    if (found == nullptr) {
        return;
    }
    if (undoing_ && found->batch != 0 && found->batch == undoing_batch_) {
        show_message(core::tr("Still undoing the last one"), false);
        return;
    }
    std::shared_ptr<const RetryOperation> retry = std::move(found->retry);
    const std::uint64_t retry_batch = found->batch;
    std::string title = found->shown.title;
    found->shown.retry_id = 0;
    found->shown.retry_count = 0;

    if (transfers_pending() == 0) {
        operation_started_ = std::chrono::steady_clock::now();
    }
    const bool move = retry->request.kind == fs::TransferKind::move;
    const std::uint64_t batch_id =
        open_batch(Purpose::user, move ? FileOperation::Kind::move : FileOperation::Kind::copy);
    Batch& batch = batches_.at(batch_id);
    batch.pending = 1;  // held until the series stops or finishes its last request
    batch.retry.emplace(RetrySeries{.retry_of = retry_batch,
                                    .title = std::move(title),
                                    .source = retry,
                                    .started = Folder::PickClock::now()});
    update_transfer_bar();
    sync_operations();
    sync_quit_confirm();
    redraw_();

    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [retry = std::move(retry), closing = closing_](const core::CancelToken& /*token*/) {
            if (closing.cancelled()) {
                return std::vector<fs::TransferRequest>{};
            }
            return fs::retry_requests(retry->request, retry->failed);
        },
        [this, alive = alive_, batch_id](std::vector<fs::TransferRequest> requests) {
            if (!*alive) {
                return;
            }
            --operations_;
            const auto it = batches_.find(batch_id);
            if (it == batches_.end() || !it->second.retry) {
                return;
            }
            RetrySeries& series = *it->second.retry;
            series.preparing = false;
            if (series.stopped) {
                if (--it->second.pending == 0) {
                    finish_batch(it);
                }
                return;
            }
            if (requests.empty()) {
                batches_.erase(it);
                update_transfer_bar();
                sync_operations();
                flush_operations_done();
                sync_quit_confirm();
                return;
            }
            series.requests = std::move(requests);
            retry_next(batch_id);
        });
}

void Browser::retry_next(std::uint64_t batch_id) {
    const auto it = batches_.find(batch_id);
    if (it == batches_.end() || !it->second.retry) {
        return;
    }
    RetrySeries& series = *it->second.retry;
    if (series.stopped || series.next >= series.requests.size()) {
        if (--it->second.pending == 0) {
            finish_batch(it);
        }
        return;
    }
    const bool first = series.next == 0;
    const bool move = series.source->request.kind == fs::TransferKind::move;
    fs::TransferRequest request = std::move(series.requests[series.next++]);
    series.current_transfer = submit(std::move(request), batch_id, series.source->empty_clipboard);
    if (first) {
        set_initial_transfer_detail(getting_ready(false, move));
    }
    redraw_();
}

void Browser::remove_empty_folder(std::filesystem::path folder, std::function<void()> done) {
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [folder = std::move(folder)](const core::CancelToken& /*token*/) {
            // Only removes an empty folder; never recursive and never trashed.
            static_cast<void>(::rmdir(folder.c_str()));
            return 0;
        },
        [this, alive = alive_, done = std::move(done)](int /*unused*/) {
            if (!*alive) {
                return;
            }
            --operations_;
            if (done) {
                done();
            }
        });
}

void Browser::finish_batch(std::map<std::uint64_t, Batch>::iterator batch) {
    const std::uint64_t batch_id = batch->first;
    Batch completed = std::move(batch->second);
    batches_.erase(batch);
    const std::uint64_t retry_of = completed.retry ? completed.retry->retry_of : 0;
    const bool moved_any =
        !completed.items.empty() || !completed.kept.empty() || completed.replaced > 0;
    if (completed.no_undo) {
        completed.items.clear();
        completed.replaced = 0;
        completed.kept.clear();
        completed.changed_names.clear();
        completed.changed_names_lost = 0;
        if (completed.purpose == Purpose::user) {
            supersede_undo();
            undo_.reset();  // an older operation would not undo this one
            undo_batch_ = 0;
            redo_.reset();
            folder_rename_session_.reset();
        }
    }
    if (completed.purpose == Purpose::undo) {
        std::optional<FileOperation>& target = superseded_ ? superseded_undo_ : undo_;
        leave_unfinished(target, completed.settled, std::move(completed.left));
        if (!target) {
            clear_retry_for_batch(undoing_batch_);
            if (!superseded_) {
                undo_batch_ = 0;
            }
        }
    } else if (completed.purpose == Purpose::redo && !superseded_) {
        leave_unfinished(redo_, completed.settled, std::move(completed.left));
    }
    const bool remove_folder = !completed.created_folder.empty() &&
                               ((completed.purpose == Purpose::undo &&
                                 (!undo_ || undo_->created_folder != completed.created_folder)) ||
                                (completed.purpose == Purpose::redo && !moved_any));
    FileOperation operation{
        .kind = completed.kind,
        .items = std::move(completed.items),
        .strangers = std::move(completed.strangers),
        .modes = {},
        .kept = std::move(completed.kept),
        .replaced = completed.replaced,
        .changed_names = std::move(completed.changed_names),
        .changed_names_lost = completed.changed_names_lost,
        .created_folder = completed.no_undo ? std::filesystem::path{} : completed.created_folder};
    if (remove_folder) {
        auto pending = std::make_shared<FileOperation>(std::move(operation));
        remove_empty_folder(completed.created_folder,
                            [this, pending = std::move(pending), purpose = completed.purpose,
                             failed = completed.failed, batch_id, retry_of] {
                                record(std::move(*pending), purpose, failed, batch_id, retry_of);
                            });
        return;
    }
    record(std::move(operation), completed.purpose, completed.failed, batch_id, retry_of);
    if (completed.retry) {
        RetrySeries& series = *completed.retry;
        if (series.stopped) {
            series.combined.cancelled = true;
            series.combined.failed.clear();
        }
        if (series.failed_overflow) {
            series.combined.failed.clear();
        }
        const std::uint64_t entry_batch =
            retry_of != 0 && undo_batch_ == retry_of ? retry_of : batch_id;
        remember_finished(std::move(series.title), series.source->request, series.combined,
                          entry_batch, true, series.source->empty_clipboard);
        const bool report = !active_transfer_ || series.was_active;
        if (report) {
            const auto [message, problem] =
                transfer_done_message(series.source->request, series.combined);
            show_message(message, problem);
        }
        for (const auto& [destination, placed] : series.arrived) {
            select_arrived_in_active_tab(destination, placed, series.started);
        }
        if (!active_transfer_) {
            for_the_rest_.reset();
            copy_started_.reset();
        }
        count_operation(series.source->request, series.combined, series.started, !active_transfer_);
        update_transfer_bar();
        sync_operations();
        flush_operations_done();
        sync_quit_confirm();
    }
    if (completed.purpose == Purpose::user && !completed.created_folder.empty()) {
        if (!moved_any) {
            remove_empty_folder(completed.created_folder);
        } else if (!completed.cancelled) {
            if (const std::shared_ptr<Folder> target = completed.created_parent.lock();
                target && current_folder() == target &&
                !target->picked_since(completed.created_at) && !overlay_open() &&
                !typing_in_field()) {
                const std::string name = completed.created_folder.filename().string();
                target->expect_name(name);
                editor_.start(target, name, true);
                if (!completed.no_undo && undo_ &&
                    undo_->created_folder == completed.created_folder) {
                    folder_rename_session_ = editor_.session();
                }
            }
        }
    }
    if (completed.extract) {
        ExtractSeries& series = *completed.extract;
        for (FinishedOperation& recent : std::views::reverse(series.deferred_recent)) {
            push_recent_operation(std::move(recent));
        }
        if (series.many()) {
            for (const auto& [destination, placed] : series.arrived) {
                select_arrived_in_active_tab(destination, placed, series.started);
            }
            const auto stopped_text = [&series] {
                return series.extracted == 0 ? std::string{core::tr("Stopped: nothing extracted")}
                                             : core::trnf("Stopped: {} of {} archive extracted",
                                                          "Stopped: {} of {} archives extracted",
                                                          series.archives.size(), series.extracted,
                                                          series.archives.size());
            };
            if (series.stopped) {
                show_message(stopped_text(), false);
            } else if (!series.problems.empty()) {
                show_message(series.problems.size() == 1
                                 ? series.problems.front()
                                 : core::trf("{} and {} more", series.problems.front(),
                                             series.problems.size() - 1),
                             series.any_error || series.extracted > 0);
            } else if (series.any_cancelled) {
                show_message(stopped_text(), false);
            } else if (series.extracted > 0) {
                std::string message =
                    series.bytes_done > 0
                        ? core::trf("{} ({})", transferred(true, false, series.files_done),
                                    format_size(series.bytes_done))
                        : transferred(true, false, series.files_done);
                if (series.renamed > 0) {
                    message = core::trnf("{} · {} name changed to one the disk accepts",
                                         "{} · {} names changed to ones the disk accepts",
                                         series.renamed, message, series.renamed);
                }
                show_message(message, false);
            }
        } else if (series.stopped && !series.submitted_any) {
            show_message(core::tr("Stopped: nothing extracted"), false);
        } else if (!series.stopped && !series.submitted_any && !series.problems.empty()) {
            show_message(series.problems.front(), series.any_error);
        }
        update_transfer_bar();
        sync_operations();
        flush_operations_done();
        sync_quit_confirm();
    }
}

void Browser::transfer_done(fs::TransferId id, const fs::TransferRequest& request,
                            const fs::TransferResult& result) {
    Submitted submitted;
    if (const auto it = std::ranges::find(submitted_, id, &Submitted::id); it != submitted_.end()) {
        submitted = std::move(*it);
        submitted_.erase(it);
    }
    const auto batch_before = batches_.find(submitted.batch);
    const bool many_extract = batch_before != batches_.end() && batch_before->second.extract &&
                              batch_before->second.extract->many();
    const bool in_retry = batch_before != batches_.end() && batch_before->second.retry;
    const bool has_created_folder =
        batch_before != batches_.end() && !batch_before->second.created_folder.empty();
    if (in_retry) {
        RetrySeries& series = *batch_before->second.retry;
        series.current_transfer.reset();
        if (result.cancelled) {
            series.stopped = true;
        }
    }
    const bool has_problem =
        !result.refused.empty() || !result.errors.empty() || !result.warnings.empty();
    if (!result.not_run && !in_retry) {
        std::string title =
            submitted.title.empty() ? transfer_title(request) : std::move(submitted.title);
        if (many_extract && has_problem) {
            batch_before->second.extract->deferred_recent.push_back(
                finished_operation(std::move(title), result));
        } else {
            remember_finished(std::move(title), request, result, submitted.batch,
                              !has_created_folder, submitted.empty_clipboard);
        }
    }
    const bool was_active = !active_transfer_ || *active_transfer_ == id;
    if (!in_retry) {
        count_operation(request, result, submitted.at, was_active);
    }
    if (was_active) {
        active_transfer_.reset();
        active_detail_.clear();
        active_fraction_ = -1.0F;
        active_uploading_ = false;
        if (!submitted_.empty()) {
            active_transfer_ = submitted_.front().id;
        }
    }
    // Another program's cut that moved something: nobody should move those files again. Unless
    // the clipboard holds something else by now.
    if (submitted.empty_clipboard && !result.placed.empty() && system_.clear &&
        system_.generation && system_.generation() == *submitted.empty_clipboard) {
        system_.clear();
    }
    if (in_retry) {
        forget_thumbnails(request, result);
        refresh_disk_usage();
        if (was_active) {
            if (active_transfer_) {
                for_the_rest_.reset();  // the next one is another operation
            }
            copy_started_.reset();
            conflict_.close();
        }
        update_transfer_bar();
    } else if (was_active) {
        report_done(request, result, submitted.at, !many_extract);
        if (transfers_pending() > 0) {
            update_transfer_bar();
        }
    } else {
        update_transfer_bar();
    }
    recheck_results(request, result);
    const auto batch = batches_.find(submitted.batch);
    if (batch != batches_.end()) {
        Batch& done = batch->second;
        done.items.insert(done.items.end(), result.items.begin(), result.items.end());
        done.strangers.insert(done.strangers.end(), result.strangers.begin(),
                              result.strangers.end());
        done.settled.insert(done.settled.end(), result.settled.begin(), result.settled.end());
        done.left.insert(done.left.end(), result.left.begin(), result.left.end());
        done.replaced += result.replaced;
        done.kept.insert(done.kept.end(), result.kept.begin(), result.kept.end());
        done.changed_names.insert(done.changed_names.end(), result.changed_names.begin(),
                                  result.changed_names.end());
        done.changed_names_lost += result.changed_names_lost;
        if (done.purpose != Purpose::user) {
            undo_names_left_ += result.not_given_back;
            undo_gone_ += result.gone;
            undo_back_ += result.brought_back.size();
        }
        if (done.retry) {
            RetrySeries& series = *done.retry;
            series.was_active = series.was_active || was_active;
            if (!result.placed.empty()) {
                std::vector<std::string>& placed = series.arrived[request.destination];
                placed.insert(placed.end(), result.placed.begin(), result.placed.end());
                series.combined.placed.insert(series.combined.placed.end(), result.placed.begin(),
                                              result.placed.end());
            }
            series.combined.files_done += result.files_done;
            series.combined.bytes_done += result.bytes_done;
            series.combined.renamed += result.renamed;
            series.combined.cancelled = series.combined.cancelled || result.cancelled;
            series.combined.background_cleanup =
                series.combined.background_cleanup || result.background_cleanup;
            series.combined.no_undo = series.combined.no_undo || result.no_undo;
            if (!result.refused.empty()) {
                if (series.combined.refused.empty() && series.combined.errors.empty()) {
                    series.combined.refused = result.refused;
                } else {
                    series.combined.errors.push_back(result.refused);
                }
            }
            series.combined.errors.insert(series.combined.errors.end(), result.errors.begin(),
                                          result.errors.end());
            series.combined.warnings.insert(series.combined.warnings.end(), result.warnings.begin(),
                                            result.warnings.end());
            if (!result.cancelled && !series.failed_overflow) {
                std::vector<fs::PlacedItem> part_failed;
                if (!result.failed.empty()) {
                    part_failed = result.failed;
                } else if (!result.refused.empty()) {
                    part_failed = retry_items_of(request);
                } else if (result.errors.size() > request.most_failed) {
                    series.failed_overflow = true;
                    series.combined.failed.clear();
                }
                if (!part_failed.empty()) {
                    const std::size_t limit = series.source->request.most_failed;
                    if (part_failed.size() > limit - series.combined.failed.size()) {
                        series.failed_overflow = true;
                        series.combined.failed.clear();
                    } else {
                        series.combined.failed.insert(series.combined.failed.end(),
                                                      std::make_move_iterator(part_failed.begin()),
                                                      std::make_move_iterator(part_failed.end()));
                    }
                }
            }
        }
        if (done.extract) {
            ExtractSeries& series = *done.extract;
            if (!result.cancelled && result.refused.empty() && !result.placed.empty()) {
                ++series.extracted;
                series.files_done += result.files_done;
                series.bytes_done += result.bytes_done;
                series.renamed += result.renamed;
            }
            if (series.many()) {
                if (result.cancelled) {
                    series.any_cancelled = true;
                }
                if (!result.placed.empty()) {
                    std::vector<std::string>& placed = series.arrived[request.destination];
                    placed.insert(placed.end(), result.placed.begin(), result.placed.end());
                }
                std::string detail;
                if (!result.refused.empty()) {
                    detail = result.refused;
                } else if (!result.errors.empty()) {
                    detail = result.errors.front();
                } else if (!result.warnings.empty()) {
                    detail = result.warnings.front();
                }
                if (!detail.empty()) {
                    const std::string archive = request.source.filename().string();
                    const std::string prefix = archive.empty() ? std::string{} : archive + ": ";
                    series.problems.push_back(prefix.empty() || detail.starts_with(prefix)
                                                  ? std::move(detail)
                                                  : prefix + detail);
                    series.any_error = true;
                }
            }
        }
        done.cancelled = done.cancelled || result.cancelled;
        done.no_undo = done.no_undo || result.no_undo;
        done.failed =
            done.failed || result.cancelled || !result.errors.empty() || !result.refused.empty();
        --done.pending;
        if (done.extract) {
            ExtractSeries& series = *done.extract;
            series.current_transfer.reset();
            if (series.stopped || series.next >= series.archives.size()) {
                --done.pending;
            } else {
                extract_next(submitted.batch);
            }
        }
        if (done.retry) {
            if (done.retry->stopped || done.retry->next >= done.retry->requests.size()) {
                --done.pending;
            } else {
                retry_next(submitted.batch);
            }
        }
        if (done.pending == 0) {
            finish_batch(batch);
        }
    }
    if (!result.errors.empty() && network_.probe_phone && !request.source.empty()) {
        if (!network_.probe_phone(request.source, {})) {
            for (const std::string& name : request.names) {
                if (network_.probe_phone(request.source / name, {})) {
                    break;
                }
            }
        }
    }
    sync_operations();
    sync_quit_confirm();
}

void Browser::flush_operations_done() {
    if (transfers_pending() == 0) {
        OperationsDone done = std::exchange(operations_done_, {});
        done.quitting = quit_confirm_.is_open() && pending_cleanups() == 0 && lock_pending_.empty();
        if (done.count > 0 && operations_done_handler_) {
            operations_done_handler_(done);
        }
    }
}

void Browser::count_operation(const fs::TransferRequest& request, const fs::TransferResult& result,
                              Folder::PickClock::time_point submitted, bool was_active) {
    const auto now = std::chrono::steady_clock::now();
    if (!result.cancelled && !result.not_run) {
        ++operations_done_.count;
        operations_done_.problems = operations_done_.problems || !result.errors.empty() ||
                                    !result.refused.empty() || !result.warnings.empty();
        operations_done_.time += now - operation_started_;
        switch (request.kind) {
            case fs::TransferKind::copy:
            case fs::TransferKind::move:
            case fs::TransferKind::compress:
            case fs::TransferKind::link:
                if (result.placed.empty() || request.destination.empty()) {
                    break;
                }
                if (operations_done_.result &&
                    operations_done_.result->folder == request.destination) {
                    operations_done_.result->names.insert(operations_done_.result->names.end(),
                                                          result.placed.begin(),
                                                          result.placed.end());
                    operations_done_.result->started =
                        std::max(operations_done_.result->started, submitted);
                } else {
                    operations_done_.result = OperationsDone::Result{
                        .folder = request.destination,
                        .names = result.placed,
                        .started = submitted,
                    };
                }
                break;
            case fs::TransferKind::trash:
            case fs::TransferKind::erase:
            case fs::TransferKind::empty_trash:
            case fs::TransferKind::restore:
            case fs::TransferKind::swap:
                if (!result.placed.empty() || !result.erased.empty() || result.files_done > 0) {
                    operations_done_.result.reset();
                }
                break;
        }
    }
    if (was_active) {
        operation_started_ = now;  // the next one's
    }
    flush_operations_done();
}

void Browser::forget_thumbnails(Forgotten forgotten) {
    if (!thumbnail_cache_) {
        return;
    }
    const auto append = [](auto& to, auto& from) {
        to.insert(to.end(), std::make_move_iterator(from.begin()),
                  std::make_move_iterator(from.end()));
    };
    append(forget_pending_.moved, forgotten.moved);
    append(forget_pending_.files, forgotten.files);
    append(forget_pending_.folders, forgotten.folders);
    if (!forgetting_) {
        forget_next();
    }
}

void Browser::forget_next() {
    Forgotten work = std::exchange(forget_pending_, {});
    forgetting_ = !work.moved.empty() || !work.files.empty() || !work.folders.empty();
    if (!forgetting_) {
        return;
    }
    forget_job_ = pool_.submit(
        core::Priority::prefetch,
        [cache = thumbnail_cache_, work = std::move(work)](const core::CancelToken& token) mutable {
            for (const fs::PlacedItem& item : work.moved) {
                std::error_code error;
                if (std::filesystem::exists(std::filesystem::symlink_status(item.from, error))) {
                    continue;  // there again (an undo), or never moved
                }
                work.files.push_back(item.from);
                if (std::filesystem::is_directory(item.to, error)) {
                    work.folders.push_back(item.from);
                }
            }
            cache->forget(work.files);
            cache->forget_inside(work.folders, token);
            return 0;
        },
        [this, alive = alive_](int /*unused*/) {
            if (*alive) {
                forget_next();
            }
        });
}

void Browser::forget_thumbnails(const fs::TransferRequest& request,
                                const fs::TransferResult& result) {
    if (!result.kept.empty() || !result.brought_back.empty()) {
        // A photo and the one it replaced may have the same date to the second.
        Forgotten swapped{.moved = {}, .files = result.brought_back, .folders = {}};
        for (const fs::KeptFile& file : result.kept) {
            swapped.moved.push_back({.from = file.from, .to = file.to});
            swapped.files.push_back(file.to);
            if (!file.trashed.empty()) {
                swapped.files.push_back(file.trashed);
            }
        }
        forget_thumbnails(std::move(swapped));
    }
    switch (request.kind) {
        case fs::TransferKind::move: {
            Forgotten forgotten{.moved = result.items, .files = {}, .folders = {}};
            // A file that replaced one is not among the items, nor a folder merged into one.
            std::unordered_set<std::string_view> placed;
            for (const fs::PlacedItem& item : result.items) {
                placed.insert(item.from.native());
            }
            for (const std::string& name : request.names) {
                const std::filesystem::path from = request.source / name;
                if (!placed.contains(from.native())) {
                    forgotten.moved.push_back(
                        {.from = from, .to = request.destination / from.filename()});
                }
            }
            forget_thumbnails(std::move(forgotten));
            break;
        }
        case fs::TransferKind::trash:
        case fs::TransferKind::restore:
            forget_thumbnails({.moved = result.items, .files = {}, .folders = {}});
            break;
        case fs::TransferKind::erase:
        case fs::TransferKind::empty_trash:
            forget_thumbnails(
                {.moved = {}, .files = result.erased, .folders = result.erased_folders});
            break;
        case fs::TransferKind::copy:
        case fs::TransferKind::compress:
        case fs::TransferKind::link:
        case fs::TransferKind::swap:
            break;
    }
}

void Browser::select_arrived_in_active_tab(const std::filesystem::path& destination,
                                           const std::vector<std::string>& placed,
                                           Folder::PickClock::time_point since) {
    if (placed.empty()) {
        return;
    }
    const Tab& tab = tabs_.at(active_);
    if (const std::shared_ptr<Folder> folder = folder_of(*tab.primary);
        folder && folder->path() == destination) {
        folder->select_arrived(placed, since);
    }
    if (tab.secondary) {
        if (const std::shared_ptr<Folder> folder = folder_of(*tab.secondary);
            folder && folder->path() == destination) {
            folder->select_arrived(placed, since);
        }
    }
}

void Browser::report_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                          Folder::PickClock::time_point submitted, bool select_arrived) {
    forget_thumbnails(request, result);
    refresh_disk_usage();
    for_the_rest_.reset();
    copy_started_.reset();
    conflict_.close();
    if (transfers_pending() == 0) {
        status_bar_.set_transfer(std::nullopt);
    }
    if (result.not_run) {
        return;  // the one that was stopped, or left a file, said so
    }
    if (request.kind == fs::TransferKind::trash) {
        trash_done(result);
        return;
    }
    if (request.kind == fs::TransferKind::restore) {
        restore_done(result);
        return;
    }
    if (request.kind == fs::TransferKind::swap) {
        swap_done(result);
        return;
    }
    if (request.kind == fs::TransferKind::erase || request.kind == fs::TransferKind::empty_trash) {
        erase_done(request, result);
        return;
    }
    if (request.kind == fs::TransferKind::compress) {
        compress_done(request, result, submitted);
        return;
    }
    if (request.kind == fs::TransferKind::link) {
        links_done(request, result, submitted);
        return;
    }
    const auto [message, problem] = transfer_done_message(request, result);
    show_message(message, problem);
    // What arrived is selected, when its folder is shown in either pane of the active tab.
    if (select_arrived) {
        select_arrived_in_active_tab(request.destination, result.placed, submitted);
    }
}

void Browser::compress_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                            Folder::PickClock::time_point submitted) {
    if (!result.refused.empty()) {
        show_message(result.refused, true);
        return;
    }
    if (result.cancelled) {
        show_message(core::tr("Stopped: no archive made"), false);
        return;
    }
    if (result.placed.empty()) {
        return;
    }
    const std::shared_ptr<Folder> shown = current_folder();
    // Search results do not show where it went.
    const std::string name = shown && shown->is_search()
                                 ? (request.destination.filename() / result.placed.front()).string()
                                 : result.placed.front();
    const std::size_t files = result.files_done;
    if (!result.errors.empty()) {
        show_message(core::trf("Made “{}”; {} left out: {}", name, result.errors.size(),
                               result.errors.front()),
                     true);
    } else {
        show_message(core::trnf("Compressed {} file into “{}”", "Compressed {} files into “{}”",
                                files, files, name),
                     false);
    }
    // Named at once, as a new folder is: when it is in the folder shown.
    if (const std::shared_ptr<Folder> folder = current_folder();
        folder && folder->path() == request.destination && !folder->picked_since(submitted)) {
        folder->expect_name(name);
        if (!editor_.active()) {
            editor_.start(folder, name, false);
        }
    }
}

void Browser::links_done(const fs::TransferRequest& request, const fs::TransferResult& result,
                         Folder::PickClock::time_point submitted) {
    const std::size_t made = result.placed.size();
    if (!result.refused.empty()) {
        show_message(result.refused, true);
    } else if (result.cancelled) {
        show_message(
            core::trnf("Stopped: {} link made so far", "Stopped: {} links made so far", made, made),
            false);
    } else if (!result.errors.empty()) {
        show_message(
            core::trnf("Made {} link; {} could not be: {}", "Made {} links; {} could not be: {}",
                       made, made, result.errors.size(), result.errors.front()),
            true);
    } else if (result.placed.empty()) {
        show_message(core::tr("Nothing to do: every name was skipped"), false);
    } else {
        show_message(core::trnf("Made {} link", "Made {} links", made, made), false);
    }
    // Selected, ready to rename or drag away, when their folder is the one shown.
    if (const std::shared_ptr<Folder> folder = current_folder();
        folder && folder->path() == request.destination && !result.placed.empty()) {
        folder->select_arrived(result.placed, submitted);
    }
}

bool Browser::can_go_to_link_target() const {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || folder->is_trash() || folder->is_archive()) {
        return false;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    const std::vector<std::string> names = targets(*folder);
    return cursor != nullptr && cursor->is_link && names.size() == 1 &&
           names.front() == cursor->name;
}

void Browser::go_to_link_target() {
    if (!can_go_to_link_target()) {
        return;
    }
    const std::shared_ptr<Folder> folder = current_folder();
    const std::filesystem::path link = folder->path_of(*folder->cursor_entry());
    link_target_job_.cancel();
    link_target_job_ = pool_.submit(
        core::Priority::visible,
        [link](const core::CancelToken& /*token*/) { return fs::link_target(link); },
        [this, alive = alive_, from = std::weak_ptr<Folder>{folder},
         link](std::optional<fs::LinkTarget> target) {
            if (const std::shared_ptr<Folder> origin = from.lock();
                !*alive || !origin || current_folder() != origin) {
                return;  // the user moved on meanwhile
            }
            const std::string name = link.filename().string();
            if (!target) {
                show_message(core::trf("Cannot read the link “{}”", name), true);
            } else if (target->state == fs::LinkTarget::State::missing) {
                show_message(
                    core::trf("“{}” leads to {}, which is not there", name, target->contents),
                    true);
            } else if (target->state == fs::LinkTarget::State::unreachable) {
                show_message(
                    core::trf("“{}” leads to {}, which cannot be reached", name, target->contents),
                    true);
            } else {
                show_items({target->path}, false);
                return;
            }
            redraw_();
        });
}

void Browser::create_links() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || folder->is_trash() || folder->is_archive() || refuse_results(*folder)) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    const std::size_t count = names.size();
    // Recorded as a copy, as Compress is: Ctrl+Z moves the new links to the trash, never what
    // they lead to.
    submit({.kind = fs::TransferKind::link,
            .source = folder->path(),
            .names = std::move(names),
            .destination = folder->path()},
           open_batch(Purpose::user, FileOperation::Kind::copy));
    set_initial_transfer_detail(core::trnf("Making {} link…", "Making {} links…", count, count));
    redraw_();
}

void Browser::link_paths(const std::filesystem::path& destination,
                         const std::vector<std::filesystem::path>& paths) {
    // Recorded as a copy, as Create Link is: Ctrl+Z moves the new links to the trash.
    const std::uint64_t batch = open_batch(Purpose::user, FileOperation::Kind::copy);
    for (auto& [source, names] : by_folder(paths)) {
        submit({.kind = fs::TransferKind::link,
                .source = source,
                .names = std::move(names),
                .destination = destination},
               batch);
    }
    set_initial_transfer_detail(
        core::trnf("Making {} link…", "Making {} links…", paths.size(), paths.size()));
    redraw_();
}

namespace {

// Takes the folder they share off names: "Trip" off {"Trip/a.jpg", "Trip/day 1/a.jpg"}.
std::filesystem::path take_shared_folder(std::vector<std::string>& names) {
    std::filesystem::path shared = std::filesystem::path{names.front()}.parent_path();
    for (const std::string& name : names) {
        while (!shared.empty() && !name.starts_with(shared.string() + "/")) {
            shared = shared.parent_path();
        }
    }
    if (!shared.empty()) {
        for (std::string& name : names) {
            name.erase(0, shared.string().size() + 1);
        }
    }
    return shared;
}

}  // namespace

void Browser::compress(bool tar_gz) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || folder->is_trash() || folder->is_archive()) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    bool first_is_folder = false;
    for (const fs::Entry& entry : folder->entries()) {
        if (entry.name == names.front()) {
            first_is_folder = entry.is_directory();
        }
    }
    std::filesystem::path source = folder->path();
    if (folder->is_search()) {
        source = folder->base();
        if (const std::filesystem::path shared = take_shared_folder(names); !shared.empty()) {
            source /= shared;
        }
    }
    std::string name = fs::archive_name_for(names, first_is_folder, tar_gz);
    submit({.kind = fs::TransferKind::compress,
            .source = source,
            .names = std::move(names),
            .destination = source,
            .force_copy = false,
            .archive_name = std::move(name),
            .root = folder->base(),
            .tar_gz = tar_gz},
           open_batch(Purpose::user, FileOperation::Kind::copy));
    set_initial_transfer_detail(std::string{core::tr("Getting ready to compress…")});
    redraw_();
}

namespace {

// What a transfer touched: the name of the one item, or "3 items".
std::string placed_items(const fs::TransferResult& result) {
    const std::size_t items = result.placed.size();
    return items == 1 ? core::trf("“{}”", result.placed.front())
                      : core::trnf("{} item", "{} items", items, items);
}

// placed_items() and the sidecars that went along, as the engine counted them.
std::string placed_with_sidecars(const fs::TransferResult& result) {
    std::string what = placed_items(result);
    if (const std::size_t sidecars = result.files_done - result.placed.size(); sidecars > 0) {
        what = core::trnf("{} with {} darktable sidecar", "{} with {} darktable sidecars", sidecars,
                          what, sidecars);
    }
    return what;
}

}  // namespace

void Browser::trash_done(const fs::TransferResult& result) {
    const std::string what = placed_with_sidecars(result);
    if (!result.refused.empty()) {
        show_message(result.refused, true);
    } else if (result.cancelled) {
        show_message(core::trf("Stopped: {} moved to the trash so far", what), false);
    } else if (!result.errors.empty()) {
        show_message(core::trf("{} moved to the trash; {} could not be: {}", what,
                               result.errors.size(), result.errors.front()),
                     true);
    } else if (!result.placed.empty()) {
        show_message(core::trf("{} moved to the trash", what), false);
    }
    if (!result.trash_top.empty()) {
        remember_extra_trash(result.trash_top);
    }
    if (disk_usage_panel_.is_open() && !result.placed.empty()) {
        disk_usage_panel_.rescan();
    }
}

void Browser::set_extra_trashes(std::vector<std::filesystem::path> tops) {
    extra_trashes_ = std::move(tops);
    fs::set_extra_trash_tops(extra_trashes_);
    reload_trash_views();
}

void Browser::remember_extra_trash(const std::filesystem::path& top) {
    if (!top.is_absolute() || extra_trashes_.size() >= State::kMaxExtraTrashes ||
        std::ranges::find(extra_trashes_, top) != extra_trashes_.end()) {
        return;
    }
    extra_trashes_.push_back(top);
    fs::set_extra_trash_tops(extra_trashes_);
    reload_trash_views();
}

void Browser::reload_trash_views() {
    trash_model_.open(fs::trash_path());
    for_each_pane([](Pane& each) {
        if (const std::shared_ptr<Folder> folder = folder_of(each); folder && folder->is_trash()) {
            each.columns.open(fs::trash_path());
            if (each.mode == Mode::grid) {
                each.columns.suspend();
                each.grid.show(each.columns.focused_folder());
            } else if (each.mode == Mode::details) {
                each.columns.suspend();
                each.details.show(each.columns.focused_folder());
            }
        }
    });
}

void Browser::restore_done(const fs::TransferResult& result) {
    const std::string what = placed_with_sidecars(result);
    if (!result.refused.empty()) {
        show_message(result.refused, true);
    } else if (result.cancelled) {
        show_message(core::trf("Stopped: {} restored so far", what), false);
    } else if (!result.errors.empty()) {
        show_message(core::trf("Restored {}; {} could not be: {}", what, result.errors.size(),
                               result.errors.front()),
                     true);
    } else if (result.placed.empty()) {
        show_message(core::tr("Nothing restored: every name was skipped"), false);
    } else {
        show_message(core::trf("Restored {}", what), false);
    }
}

void Browser::swap_done(const fs::TransferResult& result) {
    if (result.cancelled) {
        show_message(core::trnf("Stopped: {} replaced file swapped so far",
                                "Stopped: {} replaced files swapped so far", result.files_done,
                                result.files_done),
                     false);
    } else if (!result.errors.empty()) {
        show_message(core::trnf("Swapped {} replaced file; {} could not be: {}",
                                "Swapped {} replaced files; {} could not be: {}", result.files_done,
                                result.files_done, result.errors.size(), result.errors.front()),
                     true);
    } else if (result.kept.empty() && result.brought_back.empty() && result.gone == 0) {
        show_message(core::tr("Nothing to do: every name was skipped"), false);
    }
}

void Browser::erase_done(const fs::TransferRequest& request, const fs::TransferResult& result) {
    const std::string what = placed_items(result);
    const std::string size =
        result.bytes_done > 0 ? std::format(" ({})", format_size(result.bytes_done)) : "";
    if (!result.refused.empty()) {
        show_message(result.refused, true);
    } else if (result.cancelled) {
        show_message(core::trf("Stopped: {} deleted so far", what), false);
    } else if (!result.errors.empty()) {
        show_message(core::trf("Deleted {}; {} could not be: {}", what, result.errors.size(),
                               result.errors.front()),
                     true);
    } else if (request.kind == fs::TransferKind::empty_trash) {
        show_message(core::trf("Emptied the trash: {} deleted{}", what, size), false);
    } else {
        show_message(core::trf("Deleted {} permanently{}", what, size), false);
    }
}

namespace {

// A new folder or file as it was made: an empty folder, or a file as long as its template (or
// empty). Only then does Ctrl+Z take it away.
bool unchanged_since_made(const fs::PlacedItem& item) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(item.to, error);
    if (error) {
        return false;
    }
    if (std::filesystem::is_directory(status)) {
        return std::filesystem::is_empty(item.to, error) && !error;
    }
    if (!std::filesystem::is_regular_file(status)) {
        return false;
    }
    const std::uintmax_t size = std::filesystem::file_size(item.to, error);
    if (error) {
        return false;
    }
    if (item.from.empty()) {
        return size == 0;
    }
    const std::uintmax_t made_from = std::filesystem::file_size(item.from, error);
    return !error && size == made_from;
}

}  // namespace

namespace {

// A replaced file's old contents are gone: an undo says so.
std::string cannot_undo(std::size_t replaced) {
    return core::trnf("{} replaced file cannot be brought back",
                      "{} replaced files cannot be brought back", replaced, replaced);
}

// Names a disk refused, which an undo could not give back.
std::string names_left(std::size_t count) {
    return core::trnf("{} name inside a folder stays changed",
                      "{} names inside folders stay changed", count, count);
}

}  // namespace

std::vector<std::shared_ptr<Folder>> Browser::shown_results() {
    std::vector<std::shared_ptr<Folder>> found;
    const auto add = [&found](std::shared_ptr<Folder> folder) {
        if (folder && folder->is_search()) {
            found.push_back(std::move(folder));
        }
    };
    for_each_pane([&add](Pane& each) {
        if (each.mode != Mode::columns) {
            add(folder_of(each));
        } else if (each.columns.column_count() > 0) {
            add(each.columns.column(0).shared_folder());
        }
    });
    return found;
}

void Browser::recheck_results(const std::vector<std::filesystem::path>& changed,
                              const std::vector<fs::PlacedItem>& renamed) {
    for (const std::shared_ptr<Folder>& folder : shown_results()) {
        folder->recheck(changed, renamed);
    }
}

void Browser::recheck_results(const fs::TransferRequest& request,
                              const fs::TransferResult& result) {
    const std::vector<std::shared_ptr<Folder>> shown = shown_results();
    if (shown.empty()) {
        return;
    }
    if (result.items.size() + result.kept.size() + result.brought_back.size() +
            result.erased.size() + result.erased_folders.size() + request.names.size() >
        kMaxRechecked) {
        for (const std::shared_ptr<Folder>& folder : shown) {
            folder->reload();
        }
        return;
    }
    std::vector<std::filesystem::path> changed;
    for (const fs::PlacedItem& item : result.items) {
        changed.push_back(item.from);
        changed.push_back(item.to);
    }
    for (const fs::KeptFile& file : result.kept) {
        changed.push_back(file.from);
        changed.push_back(file.to);
    }
    changed.insert(changed.end(), result.brought_back.begin(), result.brought_back.end());
    changed.insert(changed.end(), result.erased.begin(), result.erased.end());
    changed.insert(changed.end(), result.erased_folders.begin(), result.erased_folders.end());
    // What replaced a file, was merged into a folder or went only in part is not among the items.
    const bool copies = request.kind == fs::TransferKind::copy;
    const bool moves = request.kind == fs::TransferKind::move;
    for (const std::string& name : request.names) {
        // Trashed items are known by their real paths, which may not go through a linked folder.
        if (moves || request.kind == fs::TransferKind::erase ||
            request.kind == fs::TransferKind::trash) {
            changed.push_back(request.source / name);
        }
        if (copies || moves) {
            changed.push_back(request.destination / std::filesystem::path{name}.filename());
        }
    }
    if (request.kind != fs::TransferKind::trash && !request.destination.empty()) {
        for (const std::string& name : result.placed) {
            changed.push_back(request.destination / name);
        }
    }
    for (const std::shared_ptr<Folder>& folder : shown) {
        folder->recheck(changed, {});
    }
}

void Browser::record(FileOperation operation, Purpose purpose, bool failed, std::uint64_t batch,
                     std::uint64_t retry_of) {
    // Transfers were looked at as each was done; these are not transfers.
    const bool transfer = operation.kind != FileOperation::Kind::rename &&
                          operation.kind != FileOperation::Kind::create &&
                          operation.kind != FileOperation::Kind::permissions;
    if (!transfer) {
        std::vector<std::filesystem::path> changed;
        for (const fs::PlacedItem& item : operation.items) {
            changed.push_back(item.from);
            changed.push_back(item.to);
        }
        const bool renames = operation.kind == FileOperation::Kind::rename;
        recheck_results(changed, renames ? operation.items : std::vector<fs::PlacedItem>{});
    }
    const std::size_t replaced = purpose == Purpose::user ? 0 : std::exchange(undo_replaced_, 0);
    const std::size_t gone = purpose == Purpose::user ? 0 : std::exchange(undo_gone_, 0);
    const std::size_t back = purpose == Purpose::user ? 0 : std::exchange(undo_back_, 0);
    const std::size_t left = purpose == Purpose::user ? 0 : std::exchange(undo_names_left_, 0);
    if (purpose != Purpose::user) {
        end_undoing();
    }
    const bool nothing =
        operation.items.empty() && operation.kept.empty() && operation.replaced == 0;
    if (nothing) {
        if (gone + back == 0 || failed || superseded_) {
            return;  // nothing was done: what Ctrl+Z undoes stays
        }
        if (back == 0) {
            show_message(cannot_undo(gone), false);
            return;
        }
        // Old files came back, but no new one was there to go: nothing to do again.
    }
    std::string what = describe(operation);
    if (const std::size_t count =
            purpose == Purpose::undo ? back : std::max(back, replaced_files(operation));
        count > 0) {
        const std::string swapped =
            purpose == Purpose::undo
                ? core::trnf("{} replaced file is back", "{} replaced files are back", count, count)
                : core::trnf("{} file replaced again", "{} files replaced again", count, count);
        what = what.empty() ? swapped : core::trf("{}; {}", what, swapped);
    }
    switch (purpose) {
        case Purpose::user:
            if (!undoing_ && undo_ && undo_batch_ != 0 && retry_of != 0 &&
                undo_batch_ == retry_of && undo_->kind == operation.kind) {
                add_part(undo_, std::move(operation));
                redo_.reset();
                folder_rename_session_.reset();
            } else {
                remember(std::move(operation));
                undo_batch_ = batch;
            }
            return;
        case Purpose::undo:
        case Purpose::redo: {
            if (superseded_) {
                break;
            }
            if (!transfer) {
                (purpose == Purpose::undo ? undo_ : redo_).reset();
                if (purpose == Purpose::undo) {
                    undo_batch_ = 0;
                }
            }
            if (!nothing) {
                if (purpose == Purpose::redo && !undo_) {
                    undo_batch_ = 0;
                }
                add_part(purpose == Purpose::undo ? redo_ : undo_, std::move(operation));
            }
            break;
        }
    }
    if (!failed) {  // otherwise the transfer's own message says what went wrong
        std::string message = purpose == Purpose::undo ? core::trf("Undone: {}", what)
                                                       : core::trf("Redone: {}", what);
        if (replaced + gone > 0) {
            message = core::trf("{}; {}", message, cannot_undo(replaced + gone));
        }
        if (left > 0) {
            message = core::trf("{}; {}", message, names_left(left));
        }
        show_message(message, false);
    } else if (left > 0) {
        show_message(core::trf("{}; {}", status_bar_.message(), names_left(left)), true);
    }
}

void Browser::supersede_undo() {
    if (undoing_ && !superseded_ && undoing_batch_ != 0 && undo_) {
        superseded_undo_ = std::move(undo_);
    }
    superseded_ = undoing_;
}

void Browser::end_undoing() {
    undoing_ = false;
    undoing_batch_ = 0;
    superseded_undo_.reset();
}

void Browser::remember(FileOperation operation) {
    supersede_undo();
    undo_ = std::move(operation);
    undo_batch_ = 0;
    redo_.reset();
    folder_rename_session_.reset();
}

void Browser::undo() {
    if (undoing_) {
        show_message(core::tr("Still undoing the last one"), false);
    } else if (!undo_) {
        show_message(core::tr("Nothing to undo"), false);
    } else if (retry_in_progress(undo_batch_)) {
        show_message(core::tr("Wait for the retry to finish"), false);
    } else {
        folder_rename_session_.reset();
        if (undo_->items.empty() && undo_->kept.empty() && undo_->replaced > 0) {
            show_message(cannot_undo(undo_->replaced), false);
            undo_.reset();
            undo_batch_ = 0;
            return;
        }
        undo_replaced_ = undo_->replaced;
        undo_gone_ = 0;
        undo_back_ = 0;
        undo_names_left_ = undo_->changed_names_lost;
        undoing_batch_ = undo_batch_;
        start_inverse(*undo_, Purpose::undo);
        if (!undoing_) {
            undoing_batch_ = 0;
        }
    }
}

void Browser::redo() {
    if (undoing_) {
        show_message(core::tr("Still undoing the last one"), false);
    } else if (!redo_) {
        show_message(core::tr("Nothing to redo"), false);
    } else {
        folder_rename_session_.reset();
        if (redo_->items.empty() && redo_->kept.empty() && redo_->replaced > 0) {
            show_message(cannot_undo(redo_->replaced), false);
            redo_.reset();
            return;
        }
        undo_replaced_ = redo_->replaced;
        undo_gone_ = 0;
        undo_back_ = 0;
        undo_names_left_ = redo_->changed_names_lost;
        start_inverse(*redo_, Purpose::redo);
    }
}

Browser::RunningTargets Browser::running_targets(const Folder& folder) const {
    RunningTargets found;
    if (pick_ || is_virtual(folder) || folder.is_archive()) {
        return found;
    }
    const std::vector<std::string> names = targets(folder);
    bool all = true;
    bool any = false;
    bool runnable = true;
    for (const fs::Entry* const entry : named_entries(folder, names)) {
        if (entry->kind != fs::EntryKind::file) {
            continue;
        }
        found.files.push_back(folder.path() / entry->name);
        const bool runs = (entry->mode & S_IXUSR) != 0;
        all = all && runs;
        any = any || runs;
        runnable = runnable && folder.type_runs(*entry);
    }
    // Folders among them: not this entry (a folder's execute bit means something else).
    if (found.files.size() != names.size() || (!any && !runnable)) {
        found.files.clear();
    }
    found.all_run = !found.files.empty() && all;
    return found;
}

void Browser::set_running(bool allow) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    RunningTargets found = running_targets(*folder);
    if (found.files.empty()) {
        return;
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [files = std::move(found.files), allow,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            return fs::set_running(files, allow, mountinfo);
        },
        [this, alive = alive_](const fs::ModeResult& result) {
            if (*alive) {
                --operations_;
                modes_done(result, Purpose::user);
            }
        });
}

void Browser::modes_done(const fs::ModeResult& result, Purpose purpose) {
    FileOperation operation{.kind = FileOperation::Kind::permissions, .items = {}, .modes = {}};
    for (const fs::ModeChange& change : result.changed) {
        operation.items.push_back({.from = change.path, .to = change.path});
    }
    operation.modes = result.changed;
    const bool failed = !result.errors.empty();
    if (purpose == Purpose::user && !failed && !operation.items.empty()) {
        show_message(describe(operation), false);
    }
    record(std::move(operation), purpose, failed);
    if (failed) {
        show_message(result.errors.size() == 1 ? result.errors.front()
                                               : core::trf("{} and {} more", result.errors.front(),
                                                           result.errors.size() - 1),
                     true);
    }
}

void Browser::ask_to_run(const std::filesystem::path& program,
                         std::function<void()> allow_and_run) {
    const std::string name = program.filename().string();
    confirm_.open(
        core::trf("Allow “{}” to run?", name),
        core::tr("It is a program, and it has not been allowed to run yet."),
        core::tr("Allow and Run"),
        [allow_and_run = std::move(allow_and_run)](bool confirmed) {
            if (confirmed) {
                allow_and_run();
            }
        },
        core::tr("Run only programs you trust: they run with your permissions."));
    redraw_();
}

void Browser::trash_paths(std::vector<std::filesystem::path> paths, Purpose purpose,
                          const std::filesystem::path& base) {
    if (paths.empty()) {
        return;
    }
    undoing_ = undoing_ || purpose != Purpose::user;
    with_sources({std::move(paths)}, base, [this, purpose](std::vector<fs::SourceItems> sources) {
        const std::uint64_t batch = open_batch(purpose, FileOperation::Kind::trash);
        submit_trash(std::move(sources), {}, batch);
    });
}

void Browser::trash_placed(const FileOperation& operation, Purpose purpose) {
    if (operation.items.empty() && operation.kept.empty()) {
        return;
    }
    undoing_ = true;
    std::vector<std::vector<std::filesystem::path>> turns;
    for (const std::vector<fs::PlacedItem>& turn : in_turns(newest_first(operation.items))) {
        std::vector<std::filesystem::path>& paths = turns.emplace_back();
        paths.reserve(turn.size());
        for (const fs::PlacedItem& item : turn) {
            paths.push_back(item.to);
        }
    }
    if (turns.empty()) {
        submit_swap(operation.kept, open_batch(purpose, FileOperation::Kind::trash));
        return;
    }
    with_sources(std::move(turns), {},
                 [this, purpose, kept = operation.kept,
                  strangers = operation.strangers](std::vector<fs::SourceItems> sources) {
                     if (sources.empty() && kept.empty()) {
                         end_undoing();
                         return;
                     }
                     const std::uint64_t batch = open_batch(purpose, FileOperation::Kind::trash);
                     submit_swap(kept,
                                 batch);  // before the items: it may have replaced one of them
                     submit_trash(std::move(sources), strangers, batch);
                 });
}

void Browser::submit_trash(std::vector<fs::SourceItems> sources,
                           const std::vector<std::filesystem::path>& strangers,
                           std::uint64_t batch) {
    for (auto& [source, names] : sources) {
        submit({.kind = fs::TransferKind::trash,
                .source = source,
                .names = std::move(names),
                .destination = home_trash_,
                .force_copy = false,
                .strangers = strangers},
               batch);
    }
}

void Browser::submit_swap(const std::vector<fs::KeptFile>& kept, std::uint64_t batch) {
    for (std::vector<fs::KeptFile>& turn : in_turns(newest_first(kept))) {
        submit({.kind = fs::TransferKind::swap,
                .source = {},
                .names = {},
                .destination = {},
                .kept = std::move(turn)},
               batch);
    }
}

void Browser::start_inverse(const FileOperation& operation, Purpose purpose) {
    superseded_ = false;
    switch (operation.kind) {
        case FileOperation::Kind::erase:
            show_message(core::tr("A permanent delete cannot be undone"), false);
            return;
        case FileOperation::Kind::permissions:
            if (operation.modes.empty()) {
                return;
            }
            undoing_ = true;
            ++operations_;
            pool_.submit(
                core::Priority::visible,
                [modes = operation.modes,
                 mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
                    return fs::restore_modes(modes, true, mountinfo);
                },
                [this, alive = alive_, purpose](const fs::ModeResult& result) {
                    if (*alive) {
                        --operations_;
                        modes_done(result, purpose);
                    }
                });
            return;
        case FileOperation::Kind::rename: {
            if (operation.items.empty()) {
                return;
            }
            // Folders were renamed after what is in them, so they go back first.
            std::vector<fs::PlacedItem> back;
            back.reserve(operation.items.size());
            const auto together = [](const fs::PlacedItem& a, const fs::PlacedItem& b) {
                return a.to.parent_path() == b.to.parent_path();
            };
            for (const auto folder :
                 operation.items | std::views::chunk_by(together) | std::views::reverse) {
                for (const fs::PlacedItem& item : folder) {
                    back.push_back({.from = item.to, .to = item.from});
                }
            }
            undoing_ = true;
            ++operations_;
            pool_.submit(
                core::Priority::visible,
                [root = operation.root, back = std::move(back),
                 mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
                    return fs::rename_paths(root, back, mountinfo);
                },
                [this, alive = alive_, purpose](const fs::PathsRenamed& result) {
                    if (*alive) {
                        --operations_;
                        renamed(result, purpose);
                    }
                });
            return;
        }
        case FileOperation::Kind::create: {
            if (operation.items.empty()) {
                return;
            }
            const fs::PlacedItem item = operation.items.front();
            undoing_ = true;
            ++operations_;
            pool_.submit(
                core::Priority::visible,
                [item](const core::CancelToken& /*token*/) { return unchanged_since_made(item); },
                [this, alive = alive_, item, purpose](bool unchanged) {
                    if (!*alive) {
                        return;
                    }
                    --operations_;
                    if (!unchanged) {
                        end_undoing();
                        show_message(core::trf("“{}” has changed since it was made: not undone",
                                               item.to.filename().string()),
                                     false);
                        return;
                    }
                    trash_paths({item.to}, purpose);
                });
            return;
        }
        case FileOperation::Kind::copy:
        case FileOperation::Kind::restore:
            // Copies go to the trash: an undo can be undone.
            trash_placed(operation, purpose);
            return;
        case FileOperation::Kind::trash: {
            if (operation.items.empty() && operation.kept.empty()) {
                return;
            }
            const std::uint64_t batch = open_batch(purpose, FileOperation::Kind::restore);
            undoing_ = true;
            std::vector<std::filesystem::path> swapped;
            for (const std::optional<FileOperation>* const part : {&undo_, &redo_}) {
                for (const fs::KeptFile& file :
                     *part ? (*part)->kept : std::vector<fs::KeptFile>{}) {
                    if (!file.trashed.empty()) {
                        swapped.push_back(file.trashed);
                    }
                }
            }
            for (const std::vector<fs::PlacedItem>& turn :
                 in_turns(newest_first(operation.items))) {
                std::vector<std::string> paths;
                paths.reserve(turn.size());
                for (const fs::PlacedItem& item : turn) {
                    paths.push_back(item.to.string());
                }
                submit({.kind = fs::TransferKind::restore,
                        .source = fs::trash_path(),
                        .names = std::move(paths),
                        .destination = {},
                        .force_copy = false,
                        .strangers = swapped},
                       batch);
            }
            submit_swap(operation.kept, batch);  // after the items: it may replace one again
            return;
        }
        case FileOperation::Kind::move: {
            std::vector<fs::TransferRequest> requests =
                move_back(operation, purpose == Purpose::redo);
            if (requests.empty()) {
                return;
            }
            const std::uint64_t batch = open_batch(purpose, FileOperation::Kind::move);
            batches_.at(batch).created_folder = operation.created_folder;
            undoing_ = true;
            for (fs::TransferRequest& request : requests) {
                submit(std::move(request), batch);
            }
            return;
        }
    }
}

Browser::~Browser() {
    *alive_ = false;
    if (network_.set_cleanups_changed) {
        network_.set_cleanups_changed({});
    }
    cancel_all_network_connects();
    closing_.cancel();
    for (auto& [id, batch] : batches_) {
        if (batch.extract) {
            batch.extract->list_cancel.cancel();
        }
    }
    pick_ask_job_.cancel();
    result_probe_job_.cancel();
    erase_.reset();
    pending_exit_ = nullptr;
    confirm_.close();
    quit_confirm_.close();
    forget_job_.cancel();
    sidebar_space_job_.cancel();
    stop_hover();
    loop_.remove(auto_scroll_timer_);
    loop_.remove(band_timer_);
}

void Browser::start_rename() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || !can_rename(*folder)) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    // The topmost selected entry, wherever the cursor is: the cursor goes to it, so the field is
    // in sight.
    const std::vector<fs::Entry>& list = folder->entries();
    const auto entry = std::ranges::find(list, names.front(), &fs::Entry::name);
    if (entry == list.end()) {
        return;
    }
    const auto index = static_cast<std::size_t>(entry - list.begin());
    const bool directory = entry->is_directory();
    quick_look_.close();
    if (folder->cursor() != index) {
        folder->set_cursor(index, SelectMode::keep);
    }
    editor_.start(folder, std::move(names), directory);
}

bool Browser::refuse_results(const Folder& folder) {
    if (!folder.is_search()) {
        return false;
    }
    show_message(core::tr("Not available in search results. Use Show in Folder first."), false);
    return true;
}

bool Browser::can_rename(const Folder& folder) {
    if (folder.is_archive()) {
        show_message(core::tr(kArchiveReadOnly), false);
        return false;
    }
    if (folder.is_trash()) {
        show_message(core::tr("The trash only gives back: right click, Restore"), false);
        return false;
    }
    return true;
}

Browser::RenameTargets Browser::rename_targets(const Folder& folder,
                                               const std::vector<std::string>& names) {
    const std::unordered_set<std::string_view> selected(names.begin(), names.end());
    const fs::Listing& listing = folder.model().listing();
    RenameTargets targets;
    targets.items.reserve(names.size());
    const bool results = folder.is_search();
    if (!results) {
        targets.entries.reserve(listing.entries().size() + listing.hidden().size());
    }
    for (const fs::Entry& listed : listing.entries()) {
        if (!results) {
            targets.entries.push_back(listed.name);
        }
        if (selected.contains(listed.name)) {
            targets.items.push_back(
                {.name = listed.name,
                 .folder = listed.is_directory(),
                 .regular = listed.kind == fs::EntryKind::file && !listed.is_link});
        }
    }
    for (std::size_t i = 0; !results && i < listing.hidden().size(); ++i) {
        targets.entries.push_back(listing.hidden()[i].name);
    }
    return targets;
}

void Browser::start_batch_rename() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || !can_rename(*folder)) {
        return;
    }
    const std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    quick_look_.close();
    RenameTargets batch = rename_targets(*folder, names);
    const auto open = [this](const std::shared_ptr<Folder>& target,
                             std::vector<fs::RenameItem> items, std::vector<std::string> entries) {
        rename_panel_.open(
            std::move(items), std::move(entries),
            [this, weak = std::weak_ptr<Folder>{target}](std::vector<fs::NameChange> changes) {
                if (const std::shared_ptr<Folder> live = weak.lock()) {
                    rename_entries(live, std::move(changes));
                }
            });
    };
    if (!folder->is_search()) {
        open(folder, std::move(batch.items), std::move(batch.entries));
        return;
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [root = folder->base(), batch = std::move(batch)](const core::CancelToken& /*token*/) {
            RenameTargets read = batch;
            read.entries = fs::paths_beside(root, read.items);
            return read;
        },
        [this, alive = alive_, weak = std::weak_ptr<Folder>{folder}, open](RenameTargets read) {
            if (!*alive) {
                return;
            }
            --operations_;
            if (const std::shared_ptr<Folder> target = weak.lock();
                target && current_folder() == target && !overlay_open() && !editor_.active() &&
                !path_entry_.active()) {
                open(target, std::move(read.items), std::move(read.entries));
            }
        });
}

bool Browser::refuse_writing(const Folder& folder) {
    if (refuse_results(folder)) {
        return true;
    }
    // Only where nothing is mounted: a folder that cannot be read may still take files (0733).
    if (folder.model().error() != std::errc::no_such_device) {
        return false;
    }
    show_message(folder.model().problem(), true);
    return true;
}

void Browser::make_new_folder(const std::filesystem::path& directory,
                              std::function<void(const std::string& name)> created) {
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [directory, mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            // A share unmounted since the folder was listed: nothing goes onto the disk beneath.
            if (const std::optional<fs::FstabMount> missing =
                    fs::missing_mount(fs::kFstab, directory)) {
                return std::pair{fs::MadeFolder{}, fs::unmounted_text(*missing)};
            }
            // TRANSLATORS: the name a new folder gets.
            const std::string base = core::trc("file name", "New Folder");
            return std::pair{
                fs::make_folder(directory, fs::default_name(base, "New Folder"), mountinfo),
                std::string{}};
        },
        [this, alive = alive_, directory,
         created = std::move(created)](const std::pair<fs::MadeFolder, std::string>& result) {
            if (!*alive) {
                return;
            }
            --operations_;
            const auto& [made, unmounted] = result;
            if (!unmounted.empty()) {
                show_message(unmounted, true);
                return;
            }
            if (made.error) {
                show_message(made.problem.empty()
                                 ? core::trf("Cannot make a folder in {}: {}",
                                             directory.filename().string(), made.error.message())
                                 : made.problem,
                             true);
                return;
            }
            created(made.name);
        });
}

void Browser::new_folder() {
    std::shared_ptr<Folder> folder = current_folder();
    if (!folder || refuse_writing(*folder)) {
        return;
    }
    const std::filesystem::path directory = folder->path();
    make_new_folder(directory, [this, weak = std::weak_ptr<Folder>{folder},
                                directory](const std::string& name) {
        const std::shared_ptr<Folder> target = weak.lock();
        if (target) {
            target->expect_name(name);  // lands when the watcher reports it
        }
        record({.kind = FileOperation::Kind::create,
                .items = {{.from = {}, .to = directory / name}},
                .modes = {}},
               Purpose::user, false);
        if (target && current_folder() == target && !editor_.active()) {
            editor_.start(target, name, true);
        }
    });
}

bool Browser::can_folder_with_selection(const Folder& folder) const {
    return !pick_ && !folder.is_trash() && !folder.is_search() && !folder.is_archive() &&
           !folder.is_phone() && folder.is_writable();
}

void Browser::new_folder_with_selection() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || refuse_writing(*folder) || !can_folder_with_selection(*folder)) {
        return;
    }
    std::vector<std::string> names = targets(*folder);
    if (names.empty()) {
        return;
    }
    quick_look_.close();
    const std::filesystem::path directory = folder->path();
    const Folder::PickClock::time_point started = Folder::PickClock::now();
    make_new_folder(directory, [this, weak = std::weak_ptr<Folder>{folder}, directory, started,
                                names = std::move(names)](const std::string& name) mutable {
        const std::filesystem::path destination = directory / name;
        const std::uint64_t batch = open_batch(Purpose::user, FileOperation::Kind::move);
        Batch& created = batches_.at(batch);
        created.created_folder = destination;
        created.created_parent = weak;
        created.created_at = started;
        submit({.kind = fs::TransferKind::move,
                .source = directory,
                .names = std::move(names),
                .destination = destination,
                .force_copy = false},
               batch);
        set_initial_transfer_detail(getting_ready(false, true));
        redraw_();
    });
}

void Browser::new_empty_file() {
    // TRANSLATORS: the name a new empty file gets.
    new_file(fs::default_name(core::trc("file name", "New File"), "New File"), {});
}

void Browser::new_file(const std::string& name, const std::filesystem::path& from) {
    std::shared_ptr<Folder> folder = current_folder();
    if (!folder || refuse_writing(*folder)) {
        return;
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [directory = folder->path(), name, from,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            if (const std::optional<fs::FstabMount> missing =
                    fs::missing_mount(fs::kFstab, directory)) {
                return std::pair{fs::MadeFile{}, fs::unmounted_text(*missing)};
            }
            return std::pair{fs::make_file(directory, name, from, mountinfo), std::string{}};
        },
        [this, alive = alive_, weak = std::weak_ptr<Folder>{folder}, directory = folder->path(),
         from](const std::pair<fs::MadeFile, std::string>& result) {
            if (!*alive) {
                return;
            }
            --operations_;
            const auto& [made, unmounted] = result;
            if (!unmounted.empty()) {
                show_message(unmounted, true);
                return;
            }
            if (made.error) {
                show_message(made.problem.empty()
                                 ? core::trf("Cannot make a file in {}: {}",
                                             directory.filename().string(), made.error.message())
                                 : made.problem,
                             true);
                return;
            }
            const std::shared_ptr<Folder> target = weak.lock();
            if (target) {
                target->expect_name(made.name);  // lands when the watcher reports it
            }
            record({.kind = FileOperation::Kind::create,
                    .items = {{.from = from, .to = directory / made.name}},
                    .modes = {}},
                   Purpose::user, false);
            if (target && current_folder() == target && !editor_.active()) {
                editor_.start(target, made.name, false);
            }
        });
}

std::vector<MenuItem> Browser::entry_menu(const std::shared_ptr<Folder>& folder) {
    const std::vector<std::string> names = targets(*folder);
    const fs::Entry* const cursor = folder->cursor_entry();
    std::vector<MenuItem> items;
    if (folder->is_trash()) {
        MenuItem back;
        back.id = "restore";
        back.label = core::tr("Restore");
        back.action = [this] { restore(); };
        items.push_back(std::move(back));
        MenuItem gone;
        gone.id = "erase";
        gone.label = core::tr("Delete Permanently…");
        gone.keys = keys_for(Command::trash);
        gone.separator = true;
        gone.action = [this] { erase(); };
        items.push_back(std::move(gone));
        return items;
    }
    const std::vector<const fs::Entry*> selected = named_entries(*folder, names);
    const auto add = [&items](std::string id, std::string label, std::string keys,
                              std::function<void()> action, bool separator = false,
                              bool enabled = true) {
        MenuItem item;
        item.id = std::move(id);
        item.label = std::move(label);
        item.keys = std::move(keys);
        item.action = std::move(action);
        item.separator = separator;
        item.enabled = enabled;
        items.push_back(std::move(item));
    };
    add("open", core::tr("Open"), "Enter", [this] {
        if (quick_look_.is_open()) {
            open_shown(Clock::now());
            return;
        }
        ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        view_key(enter, Clock::now());
    });
    if (cursor != nullptr && choices_ && open_with_) {
        MenuItem with;
        with.id = "open_with";
        with.label = core::tr("Open With");
        with.submenu = true;
        with.empty_text = core::tr("Looking for applications…");
        items.push_back(std::move(with));
        // What it would open: the selected entries of the cursor's kind (files, or folders), else
        // the cursor's; their types as known.
        std::vector<fs::Entry> files;
        for (const fs::Entry* const entry : selected) {
            if (entry->is_directory() == cursor->is_directory()) {
                fs::Entry typed = *entry;
                typed.mime = folder->mime_of(*entry);
                files.push_back(std::move(typed));
            }
        }
        fs::Entry typed = *cursor;
        typed.mime = folder->mime_of(*cursor);
        const bool offer_default = can_set_default_app(folder);
        ++menu_loads_;
        menu_loaders_.emplace_back([this, directory = folder->base(), typed = std::move(typed),
                                    files = std::move(files), offer_default] mutable {
            choices_(directory, std::move(typed),
                     [this, alive = alive_, generation = menu_generation_, directory,
                      files = std::move(files), offer_default](const AppChoices& found) {
                         if (!*alive) {
                             return;
                         }
                         --menu_loads_;
                         if (generation != menu_generation_) {
                             return;  // another menu now
                         }
                         const bool can_default = offer_default && !found.mime.empty();
                         std::vector<MenuItem> children;
                         children.reserve(found.apps.size() + (can_default ? 1U : 0U));
                         for (const AppChoice& app : found.apps) {
                             MenuItem item;
                             item.id = app.id;
                             item.label =
                                 app.is_default ? core::trf("{} (default)", app.name) : app.name;
                             item.action = [this, directory, files, id = app.id] {
                                 open_with_(directory, files, id);
                             };
                             children.push_back(std::move(item));
                         }
                         if (children.empty()) {
                             MenuItem none;  // a dimmed line says so
                             none.label = core::tr("No applications");
                             none.enabled = false;
                             children.push_back(std::move(none));
                         } else if (can_default) {
                             MenuItem set_default;
                             set_default.id = "set_default";
                             set_default.label = core::tr("Set Default Application…");
                             set_default.separator = true;
                             set_default.action = [this, mime = found.mime, apps = found.apps] {
                                 open_set_default_palette(mime, apps);
                             };
                             children.push_back(std::move(set_default));
                         }
                         menu_.set_submenu("open_with", std::move(children));
                     });
        });
    }
    const std::size_t count = names.size();
    const bool results = folder->is_search();
    const bool on_phone = folder->is_phone();
    if (results && cursor != nullptr) {
        add("show_in_folder", core::tr("Show in Folder"), "",
            [this, path = folder->path_of(*cursor)] { show_items({path}, false); });
    }
    if (!pick_ && !results && !on_phone && !selected.empty() && selected.size() == count) {
        std::vector<std::filesystem::path> archives;
        archives.reserve(selected.size());
        for (const fs::Entry* const entry : selected) {
            if (entry->is_directory()) {
                break;
            }
            fs::Entry typed = *entry;
            typed.mime = folder->mime_of(*entry);
            if (!opens_as_folder(typed)) {
                break;
            }
            archives.push_back(folder->path() / entry->name);
        }
        if (archives.size() == count) {
            add("extract", core::tr("Extract Here"), "",
                [this, archives = std::move(archives)] { extract_here(archives); });
        }
    }
    std::vector<std::filesystem::path> folders;
    for (const fs::Entry* const entry : selected) {
        if (entry->is_directory()) {
            folders.push_back(folder->path_of(*entry));
        }
    }
    if (!folders.empty() && folders.size() == count) {
        // Behind the tab shown, in their order: each right after the one before.
        add("open_tab", core::trn("Open in New Tab", "Open in New Tabs", count), "",
            [this, folders] { open_tabs(folders); });
    }
    if (folders.size() == 1 && count == 1 && !pick_) {
        add("open_other_pane",
            is_split() ? core::tr("Open in Other Pane") : core::tr("Open in Split View"), "",
            [this, path = folders.front()] { open_in_other_pane(path); });
    }
    if (cursor != nullptr && cursor->is_directory() && terminal_) {
        add("open_terminal", core::tr("Open in Terminal"), keys_for(Command::open_terminal),
            [this] { open_terminal(); });
    }
    if (!folders.empty() && folders.size() == count) {
        add("add_bookmark", core::tr("Add to Sidebar"),
            count == 1 && !results ? keys_for(Command::add_bookmark) : "",
            [this, folders] { add_to_sidebar(folders); });
    }
    if (folders.size() == 1 && count == 1 && !folder->is_archive() && !pick_) {
        add("disk_usage", core::tr("Disk Usage…"), "",
            [this, path = folders.front()] { open_disk_usage(path); });
    }
    if (!results && run_action_ && !actions_.empty()) {
        std::vector<ActionTarget> fits;
        std::vector<std::filesystem::path> paths;
        fits.reserve(selected.size());
        paths.reserve(selected.size());
        for (const fs::Entry* const entry : selected) {
            fits.push_back({.name = entry->name,
                            .folder = entry->is_directory(),
                            .mime = folder->mime_of(*entry)});
            paths.push_back(folder->path() / entry->name);
        }
        add_actions(items, fits, paths, folder->path(), false);
    }
    if (!results && run_script_ && !scripts_.empty()) {
        std::vector<std::filesystem::path> paths;
        paths.reserve(selected.size());
        for (const fs::Entry* const entry : selected) {
            paths.push_back(folder->path() / entry->name);
        }
        add_scripts(items, paths, folder->path());
    }
    if (!on_phone) {
        if (const RunningTargets running = running_targets(*folder); !running.files.empty()) {
            const bool stop = running.all_run;
            add("running",
                stop ? core::tr("Stop Running as Program") : core::tr("Allow Running as Program"),
                "", [this, stop] { set_running(!stop); });
        }
    }
    // Not in an archive or a read-only folder. Whether a result is in one, compressing tells.
    if (folder->is_writable() || results) {
        add("compress_zip", core::tr("Compress to .zip"), "", [this] { compress(false); }, true);
        add("compress_tar", core::tr("Compress to .tar.gz"), "", [this] { compress(true); });
    }
    add("copy", core::tr("Copy"), keys_for(Command::copy), [this] { take_selection(false); }, true);
    if (!on_phone) {
        add("cut", core::tr("Cut"), keys_for(Command::cut), [this] { take_selection(true); });
    }
    if (results) {
        add("copy_path", core::tr("Copy Path"), keys_for(Command::copy_path),
            [this] { copy_path(); });
    } else if (!on_phone) {
        add(
            "paste", core::tr("Paste"), keys_for(Command::paste), [this] { paste(); }, false,
            can_paste());
    }
    if (std::shared_ptr<const OtherPaneTransfer> other = other_pane_transfer(*folder)) {
        add("copy_other_pane", core::tr("Copy to Other Pane"), "",
            [this, other] { transfer_to_other_pane(*other, false); });
        if (other->can_move) {
            add("move_other_pane", core::tr("Move to Other Pane"), "",
                [this, plan = std::move(other)] { transfer_to_other_pane(*plan, true); });
        }
    }
    if (can_folder_with_selection(*folder)) {
        add("new_folder_with_selection", core::tr("New Folder with Selection"), "",
            [this] { new_folder_with_selection(); });
    }
    if (folder->is_writable()) {
        add("create_link", core::tr("Create Link"), "", [this] { create_links(); });
    }
    if (can_go_to_link_target()) {
        add("go_to_link_target", core::tr("Go to Link Target"), "",
            [this] { go_to_link_target(); });
    }
    if (!on_phone) {
        add(
            "rename", core::tr("Rename…"), keys_for(Command::rename), [this] { start_rename(); },
            true);
        add("batch_rename", core::tr("Batch Rename…"), keys_for(Command::batch_rename),
            [this] { start_batch_rename(); });
        add("trash",
            deletes_from_server(*folder) ? core::tr("Delete from Server…")
                                         : core::tr("Move to Trash"),
            keys_for(Command::trash), [this] { trash(); });
        add("erase", core::tr("Delete Permanently…"), keys_for(Command::erase),
            [this] { erase(); });
    }
    items.push_back(sort_menu());
    return items;
}

std::vector<MenuItem> Browser::folder_menu() {
    std::vector<MenuItem> items;
    const std::shared_ptr<Folder> shown = current_folder();
    const bool on_phone = shown && shown->is_phone();
    if (!on_phone) {
        MenuItem make_folder;
        make_folder.id = "new_folder";
        make_folder.label = core::tr("New Folder");
        make_folder.keys = keys_for(Command::new_folder);
        make_folder.action = [this] { new_folder(); };
        items.push_back(std::move(make_folder));

        // "New File": an empty one at once, the templates when they have been looked for.
        const auto empty_file = [this] {
            MenuItem item;
            item.id = "empty_file";
            item.label = core::tr("Empty File");
            item.keys = keys_for(Command::new_file);
            item.action = [this] { new_empty_file(); };
            return item;
        };
        MenuItem make_file;
        make_file.id = "new_file";
        make_file.label = core::tr("New File");
        make_file.submenu = true;
        make_file.children.push_back(empty_file());
        items.push_back(std::move(make_file));
        ++menu_loads_;
        menu_loaders_.emplace_back([this, empty_file] {
            pool_.submit(
                core::Priority::visible,
                [sources = place_sources_,
                 fixed = templates_dir_](const core::CancelToken& /*token*/) {
                    std::filesystem::path directory = fixed ? *fixed : fs::templates_dir(sources);
                    std::vector<std::string> names = directory.empty()
                                                         ? std::vector<std::string>{}
                                                         : fs::templates_in(directory);
                    return std::pair{std::move(directory), std::move(names)};
                },
                [this, alive = alive_, generation = menu_generation_, empty_file](
                    const std::pair<std::filesystem::path, std::vector<std::string>>& found) {
                    if (!*alive) {
                        return;
                    }
                    --menu_loads_;
                    if (generation != menu_generation_ || found.second.empty()) {
                        return;
                    }
                    std::vector<MenuItem> children{empty_file()};
                    bool first = true;
                    for (const std::string& name : found.second) {
                        MenuItem item;
                        item.id = "template:" + name;
                        item.label = name;
                        item.separator = std::exchange(first, false);
                        item.action = [this, name, from = found.first / name] {
                            new_file(name, from);
                        };
                        children.push_back(std::move(item));
                    }
                    menu_.set_submenu("new_file", std::move(children));
                });
        });

        MenuItem paste_here;
        paste_here.id = "paste";
        paste_here.label = core::tr("Paste");
        paste_here.keys = keys_for(Command::paste);
        paste_here.separator = true;
        paste_here.enabled = can_paste();
        paste_here.action = [this] { paste(); };
        items.push_back(std::move(paste_here));
    }

    if (shown) {
        MenuItem bookmark;
        bookmark.id = "add_bookmark";
        bookmark.label = core::tr("Add to Sidebar");
        bookmark.keys = keys_for(Command::add_bookmark);
        bookmark.separator = !items.empty();
        bookmark.action = [this, path = shown->path()] { add_to_sidebar({path}); };
        items.push_back(std::move(bookmark));
        if (terminal_) {
            MenuItem terminal;
            terminal.id = "open_terminal";
            terminal.label = core::tr("Open in Terminal");
            terminal.keys = keys_for(Command::open_terminal);
            terminal.action = [this, path = shown->path()] { terminal_(path); };
            items.push_back(std::move(terminal));
        }
        MenuItem copy_path;
        copy_path.id = "copy_path";
        copy_path.label = core::tr("Copy Path");
        copy_path.keys = keys_for(Command::copy_path);
        copy_path.action = [this] { this->copy_path(); };
        items.push_back(std::move(copy_path));
        if (!shown->is_trash() && !shown->is_archive() && !pick_) {
            MenuItem usage;
            usage.id = "disk_usage";
            usage.label = core::tr("Disk Usage…");
            usage.action = [this, path = shown->path()] { open_disk_usage(path); };
            items.push_back(std::move(usage));
        }
        if (run_action_ && !actions_.empty()) {
            const std::string name = shown->path().filename().string();
            const std::array<ActionTarget, 1> self{
                {{.name = name, .folder = true, .mime = fs::MimeDatabase::kDirectory}}};
            add_actions(items, self, {shown->path()}, shown->path(), true);
        }
        if (run_script_ && !scripts_.empty()) {
            add_scripts(items, {}, shown->path());  // no selection, as in Nautilus
        }
    }
    items.push_back(sort_menu());
    return items;
}

std::vector<MenuItem> Browser::results_menu() {
    std::vector<MenuItem> items;
    MenuItem again;
    again.id = "refresh";
    again.label = core::tr("Search Again");
    again.keys = keys_for(Command::refresh);
    again.action = [this] { run(Command::refresh, Clock::now()); };
    items.push_back(std::move(again));
    MenuItem path;
    path.id = "copy_path";
    path.label = core::tr("Copy Path");
    path.keys = keys_for(Command::copy_path);
    path.action = [this] { copy_path(); };
    items.push_back(std::move(path));
    items.push_back(sort_menu());
    return items;
}

void Browser::add_actions(std::vector<MenuItem>& items, std::span<const ActionTarget> targets,
                          const std::vector<std::filesystem::path>& files,
                          const std::filesystem::path& directory, bool background) {
    const std::size_t first = items.size();
    for (std::size_t i = 0; i < actions_.size(); ++i) {
        const core::Config::Action& action = actions_[i];
        if (background ? !action.background : !action_fits(action, targets, *mime_)) {
            continue;
        }
        MenuItem item;
        item.id = std::format("action:{}", i);
        item.label = action.name;
        item.action = [this, action, files, directory] { run_action_(action, files, directory); };
        if (action.submenu.empty()) {
            items.push_back(std::move(item));
            continue;
        }
        const std::string group = "actions:" + action.submenu;
        const auto found = std::ranges::find(items.begin() + static_cast<std::ptrdiff_t>(first),
                                             items.end(), group, &MenuItem::id);
        if (found != items.end()) {
            found->children.push_back(std::move(item));
            continue;
        }
        MenuItem sub;
        sub.id = group;
        sub.label = action.submenu;
        sub.submenu = true;
        sub.children.push_back(std::move(item));
        items.push_back(std::move(sub));
    }
    if (items.size() > first) {
        items[first].separator = true;
    }
}

void Browser::add_scripts(std::vector<MenuItem>& items,
                          const std::vector<std::filesystem::path>& files,
                          const std::filesystem::path& directory) {
    MenuItem sub;
    sub.id = "scripts";
    sub.label = core::tr("Scripts");
    sub.submenu = true;
    sub.separator = true;
    for (std::size_t i = 0; i < scripts_.size(); ++i) {
        MenuItem item;
        item.id = std::format("script:{}", i);
        item.label = scripts_[i].label;
        item.action = [this, script = scripts_[i], files, directory] {
            run_script_(script, files, directory);
        };
        sub.children.push_back(std::move(item));
    }
    items.push_back(std::move(sub));
}

void Browser::open_menu(float x, float y, bool keyboard) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    if (quick_look_.is_open() && targets(*folder).empty()) {
        return;
    }
    if (sidebar_.focused()) {
        sidebar_.set_focused(false);
    }
    ++menu_generation_;
    menu_loaders_.clear();
    std::vector<MenuItem> items;
    if (folder->is_archive()) {
        if (targets(*folder).empty()) {
            show_message(core::tr(kArchiveReadOnly), false);
            return;
        }
        // Inside an archive: open, or copy out (Ctrl+V extracts).
        MenuItem open_item;
        open_item.id = "open";
        open_item.label = core::tr("Open");
        open_item.keys = "Enter";
        open_item.action = [this] {
            if (quick_look_.is_open()) {
                open_shown(Clock::now());
                return;
            }
            ui::KeyEvent enter;
            enter.keysym = XKB_KEY_Return;
            view_key(enter, Clock::now());
        };
        items.push_back(std::move(open_item));
        MenuItem copy_item;
        copy_item.id = "copy";
        copy_item.label = core::tr("Copy");
        copy_item.keys = keys_for(Command::copy);
        copy_item.separator = true;
        copy_item.action = [this] { take_selection(false); };
        items.push_back(std::move(copy_item));
        if (std::shared_ptr<const OtherPaneTransfer> other = other_pane_transfer(*folder)) {
            MenuItem copy_other;
            copy_other.id = "copy_other_pane";
            copy_other.label = core::tr("Copy to Other Pane");
            copy_other.action = [this, plan = std::move(other)] {
                transfer_to_other_pane(*plan, false);
            };
            items.push_back(std::move(copy_other));
        }
        items.push_back(sort_menu());
    } else if (!targets(*folder).empty()) {
        items = entry_menu(folder);
    } else if (folder->is_search()) {
        items = results_menu();
    } else if (!folder->is_trash()) {
        items = folder_menu();
    } else {
        MenuItem empty;  // nothing is made in the trash
        empty.id = "empty_trash";
        empty.label = core::tr("Empty Trash…");
        empty.enabled = !folder->entries().empty();
        empty.action = [this] { empty_trash(); };
        items.push_back(std::move(empty));
    }
    if (items.empty()) {
        menu_loaders_.clear();
        return;
    }
    menu_.open(x, y, std::move(items), keyboard);
    // Submenus found later, once the menu they fill is open (the answer may come at once).
    for (const std::function<void()>& load : std::exchange(menu_loaders_, {})) {
        load();
    }
}

void Browser::open_menu_from_keyboard() {
    std::optional<std::pair<float, float>> anchor;
    switch (pane().mode) {
        case Mode::columns:
            anchor = pane().columns.cursor_anchor();
            break;
        case Mode::grid:
            anchor = pane().grid.cursor_anchor();
            break;
        case Mode::details:
            anchor = pane().details.cursor_anchor();
            break;
    }
    // No entry shown under the cursor: near the active pane's top left.
    ui::Rect fallback = view_area_;
    if (is_split()) {
        fallback = secondary_active() ? right_pane_area_ : left_pane_area_;
    }
    const auto [x, y] =
        anchor.value_or(std::pair{fallback.x + (fallback.width / 4.0F), fallback.y + 40.0F});
    open_menu(x, y, true);
}

void Browser::rename(const std::shared_ptr<Folder>& folder, const std::string& from,
                     const std::string& to) {
    if (!can_rename(*folder)) {
        editor_.finished(editor_.session(), true);
        return;
    }
    const std::filesystem::path path = folder->base() / from;
    const fs::PlacedItem item{.from = path, .to = path.parent_path() / to};
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [item, root = folder->base(), results = folder->is_search(),
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            if (results) {
                fs::PathsRenamed done = fs::rename_paths(root, {&item, 1}, mountinfo);
                fs::Renamed renamed;
                if (!done.problem.empty()) {
                    renamed.error = std::make_error_code(std::errc::io_error);
                }
                renamed.problem = std::move(done.problem);
                renamed.sidecars = done.sidecars;
                return renamed;
            }
            return fs::rename_entry(item.from.parent_path(), item.from.filename().string(),
                                    item.to.filename().string(), mountinfo);
        },
        [this, alive = alive_, weak = std::weak_ptr<Folder>{folder}, base = folder->base(), item,
         to, session = editor_.session()](const fs::Renamed& renamed) {
            if (!*alive) {
                return;
            }
            --operations_;
            if (renamed.error) {
                show_message(renamed.problem, true);
                editor_.finished(session, false);
                return;
            }
            // The cursor follows the new name by itself (the watcher reports a rename), unless it
            // still waits for the old one: a new folder renamed before the watcher saw it.
            // A hidden name would leave the listing: the cursor keeps it in sight.
            if (const std::shared_ptr<Folder> target = weak.lock();
                target && !target->is_search() &&
                (target->cursor_pending() || (!target->shows_hidden() && to.starts_with('.')))) {
                target->expect_name(to);
            }
            const bool merge_folder = folder_rename_session_ &&
                                      *folder_rename_session_ == session && undo_ &&
                                      undo_->created_folder == item.from;
            if (merge_folder) {
                folder_rename_session_.reset();
                rename_created_folder(*undo_, item.from, item.to);
                recheck_results({item.from, item.to}, {item});
            } else {
                record({.kind = FileOperation::Kind::rename,
                        .items = {item},
                        .modes = {},
                        .root = base},
                       Purpose::user, false);
            }
            forget_thumbnails({.moved = {item}, .files = {}, .folders = {}});
            if (!renamed.problem.empty()) {
                show_message(renamed.problem, true);
            } else if (renamed.sidecars > 0) {
                show_message(core::trnf("Renamed {} with {} darktable sidecar",
                                        "Renamed {} with {} darktable sidecars", renamed.sidecars,
                                        to, renamed.sidecars),
                             false);
            }
            editor_.finished(session, true);
        });
}

namespace {

// What is inside a folder before the folder, as rename_paths() needs.
std::vector<fs::PlacedItem> renamed_paths(const std::filesystem::path& base,
                                          const std::vector<fs::NameChange>& changes) {
    std::vector<fs::PlacedItem> items;
    items.reserve(changes.size());
    for (const fs::NameChange& change : changes) {
        items.push_back({.from = base / change.from, .to = base / change.to});
    }
    std::ranges::stable_sort(items, std::ranges::greater{}, [](const fs::PlacedItem& item) {
        return std::ranges::count(item.from.native(), '/');
    });
    return items;
}

}  // namespace

void Browser::rename_entries(std::vector<fs::NameChange> changes) {
    if (const std::shared_ptr<Folder> folder = current_folder()) {
        rename_entries(folder, std::move(changes));
    }
}

void Browser::rename_entries(const std::shared_ptr<Folder>& folder,
                             std::vector<fs::NameChange> changes) {
    if (changes.empty() || !can_rename(*folder)) {
        return;
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [root = folder->base(), items = renamed_paths(folder->base(), changes),
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            return fs::rename_paths(root, items, mountinfo);
        },
        [this, alive = alive_,
         weak = std::weak_ptr<Folder>{folder}](const fs::PathsRenamed& result) {
            if (!*alive) {
                return;
            }
            --operations_;
            renamed_entries(weak.lock(), result);
        });
}

void Browser::rename_several(const std::shared_ptr<Folder>& folder,
                             const std::vector<std::string>& names, std::string name,
                             std::string keep) {
    if (!can_rename(*folder)) {
        editor_.finished(editor_.session(), true);
        return;
    }

    struct OneNamed {
        fs::PathsRenamed result;
        std::vector<std::string> names;  // every item's name after, in the view's order
    };

    RenameTargets batch = rename_targets(*folder, names);
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [base = folder->base(), results = folder->is_search(), batch = std::move(batch),
         name = std::move(name), keep = std::move(keep),
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            const fs::RenamePlan plan = fs::plan_one_name(
                batch.items, name, results ? fs::paths_beside(base, batch.items) : batch.entries,
                keep);
            OneNamed done;
            std::vector<fs::NameChange> changes;
            std::unordered_map<std::string_view, std::string_view> after;
            for (const fs::PlannedRename& item : plan.items) {
                if (!item.problem.empty()) {
                    done.result.problem = item.problem;
                    return done;
                }
                after.emplace(item.from, item.to);
                for (const auto& [from, to] : item.sidecars) {
                    after.emplace(from, to);
                }
                if (item.to != item.from) {
                    changes.push_back({.from = item.from, .to = item.to});
                }
            }
            for (const fs::RenameItem& item : batch.items) {
                const auto it = after.find(item.name);
                done.names.emplace_back(it != after.end() ? it->second : item.name);
            }
            if (!changes.empty()) {
                done.result = fs::rename_paths(base, renamed_paths(base, changes), mountinfo);
            }
            return done;
        },
        [this, alive = alive_, weak = std::weak_ptr<Folder>{folder},
         session = editor_.session()](const OneNamed& done) {
            if (!*alive) {
                return;
            }
            --operations_;
            const fs::PathsRenamed& result = done.result;
            if (const std::shared_ptr<Folder> target = weak.lock();
                result.problem.empty() && !result.renamed.empty() && target &&
                !target->is_search() && current_folder() == target) {
                target->expect_names(done.names);  // the kept and the followers too
            }
            if (!result.renamed.empty() || !result.problem.empty()) {
                renamed(result, Purpose::user);
            }
            editor_.finished(session, result.problem.empty());
        });
}

namespace {

std::vector<std::string> new_names(const fs::PathsRenamed& result) {
    std::vector<std::string> names;
    names.reserve(result.renamed.size());
    for (const fs::PlacedItem& item : result.renamed) {
        names.push_back(item.to.filename().string());
    }
    return names;
}

}  // namespace

void Browser::renamed_entries(const std::shared_ptr<Folder>& folder,
                              const fs::PathsRenamed& result) {
    // Search results follow by themselves the new names that still match.
    if (result.problem.empty() && folder && !folder->is_search() && current_folder() == folder) {
        folder->expect_names(new_names(result));
    }
    renamed(result, Purpose::user);
}

void Browser::renamed(const fs::PathsRenamed& result, Purpose purpose) {
    if (!result.problem.empty() && result.renamed.empty() && purpose != Purpose::user) {
        end_undoing();
    }
    if (result.problem.empty() || !result.renamed.empty()) {
        keep_renamed(result, purpose);
    }
    if (result.problem.empty()) {
        return;
    }
    std::string text = result.problem;
    for (const std::string& stranded : result.stranded) {
        text = core::trf("{}; {}", text, stranded);
    }
    show_message(std::move(text), true);
}

void Browser::keep_renamed(const fs::PathsRenamed& result, Purpose purpose) {
    FileOperation operation{.kind = FileOperation::Kind::rename,
                            .items = result.renamed,
                            .modes = {},
                            .root = result.root};
    // An old name another entry of the batch took (a swap, a renumbering) is that entry's now:
    // its thumbnails go even so, burst photos having the same mtime to the second.
    std::unordered_set<std::string_view> destinations;
    destinations.reserve(operation.items.size());
    for (const fs::PlacedItem& item : operation.items) {
        destinations.insert(item.to.native());
    }
    Forgotten forgotten;
    for (const fs::PlacedItem& item : operation.items) {
        if (destinations.contains(item.from.native())) {
            forgotten.files.push_back(item.from);
        } else {
            forgotten.moved.push_back(item);
        }
    }
    forget_thumbnails(std::move(forgotten));
    const std::size_t count = operation.items.size();
    const std::string first =
        result.renamed.empty() ? std::string{} : result.renamed.front().to.filename().string();
    if (purpose != Purpose::user && count > 1) {
        if (const std::shared_ptr<Folder> folder = current_folder();
            folder && std::ranges::all_of(result.renamed, [&folder](const fs::PlacedItem& item) {
                return item.to.parent_path() == folder->path();
            })) {
            folder->expect_names(new_names(result));
        }
    }
    const bool failed = !result.problem.empty();
    record(std::move(operation), purpose, failed);
    if (failed || purpose != Purpose::user || count == 0) {
        return;
    }
    const std::size_t sidecars = result.sidecars;
    if (count == 1) {
        if (sidecars > 0) {
            show_message(
                core::trnf("Renamed {} with {} darktable sidecar",
                           "Renamed {} with {} darktable sidecars", sidecars, first, sidecars),
                false);
        }
        return;
    }
    std::string text = core::trnf("Renamed {} item", "Renamed {} items", count, count);
    if (sidecars > 0) {
        text = core::trf("{}; {}", text,
                         core::trnf("{} darktable sidecar followed",
                                    "{} darktable sidecars followed", sidecars, sidecars));
    }
    show_message(std::move(text), false);
}

void Browser::open(const std::filesystem::path& directory) {
    take_folder_view(directory, false);  // sorted once, as it is listed
    pane().columns.open(directory);
    if (pane().mode == Mode::grid) {
        pane().columns.suspend();
        pane().grid.show(pane().columns.focused_folder());
    } else if (pane().mode == Mode::details) {
        pane().columns.suspend();
        pane().details.show(pane().columns.focused_folder());
    }
    take_folder_view(directory, true);
    note_location();
}

void Browser::reveal(const std::filesystem::path& root, const std::filesystem::path& target) {
    set_mode(Mode::columns);
    pane().columns.reveal(root, target);
    note_location();
}

void Browser::show_items(const std::vector<std::filesystem::path>& items, bool details,
                         bool first_tab) {
    using Groups = std::vector<std::pair<std::filesystem::path, std::vector<std::string>>>;

    struct Looks {
        Groups groups;  // the folders, in the order their first item comes, with its items' names
        std::vector<bool> there;
        std::size_t left{0};
    };

    auto looks = std::make_shared<Looks>();
    for (const std::filesystem::path& item : items) {
        const std::filesystem::path normal = item.lexically_normal();
        const bool root = !normal.has_relative_path();
        const std::filesystem::path folder = root ? normal : normal.parent_path();
        if (folder.empty()) {
            continue;
        }
        auto group =
            std::ranges::find(looks->groups, folder, [](const auto& entry) { return entry.first; });
        if (group == looks->groups.end()) {
            group = looks->groups.insert(looks->groups.end(), {folder, {}});
        }
        if (!root) {
            group->second.push_back(normal.filename().string());
        }
    }
    looks->there.resize(looks->groups.size());
    looks->left = looks->groups.size();
    // Each folder looked at on its own mount's thread; they open once all are in.
    for (std::size_t i = 0; i < looks->groups.size(); ++i) {
        const std::filesystem::path& folder = looks->groups[i].first;
        ++looking_;
        watcher_.probe(
            folder,
            [folder](const core::CancelToken& /*token*/) {
                std::error_code error;
                return std::filesystem::is_directory(folder, error);
            },
            [this, alive = alive_, details, first_tab, looks, i](bool there) {
                if (!*alive) {
                    return;
                }
                --looking_;
                looks->there[i] = there;
                if (--looks->left > 0) {
                    return;
                }
                Groups shown;
                for (std::size_t j = 0; j < looks->groups.size(); ++j) {
                    if (looks->there[j]) {
                        shown.push_back(std::move(looks->groups[j]));
                    }
                }
                show_groups(shown, details);
                if (first_tab) {
                    split_first_tab();
                }
            });
    }
}

void Browser::show_groups(
    const std::vector<std::pair<std::filesystem::path, std::vector<std::string>>>& groups,
    bool details) {
    const std::size_t first = active_;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto& [folder, names] = groups[i];
        if (i == 0) {
            open(folder);
        } else if (!room_for_tab()) {
            break;
        } else {
            open_tab(folder, true);
        }
        if (const std::shared_ptr<Folder> shown = current_folder(); shown && !names.empty()) {
            shown->expect_names(names);
        }
    }
    if (groups.size() > 1) {
        select_tab(first);
    }
    if (details) {
        set_info_visible(true);
        info_pane_.set_expanded(true);
    }
    redraw_();
}

void Browser::note_location() {
    // A folder gone into in the grid or the details takes its view; walking through the columns
    // leaves them as they are.
    if (note_location(pane()) && per_folder_ && pane().mode != Mode::columns) {
        if (const std::shared_ptr<Folder> shown = current_folder()) {
            take_folder_view(shown->path(), true);
        }
    }
}

bool Browser::note_location(Pane& pane) {
    if (pane.mode == Mode::columns && pane.columns.revealing()) {
        return false;  // noted once the columns have unfolded
    }
    const std::shared_ptr<Folder> shown = folder_of(pane);
    if (!shown) {
        return false;
    }
    const fs::Entry* const cursor = shown->cursor_entry();
    if (!pane.history.empty() && pane.history[pane.here].folder == shown->path()) {
        if (cursor != nullptr && !shown->is_trash()) {
            pane.history[pane.here].cursor = cursor->name;
        }
        return false;
    }
    if (!pane.history.empty()) {
        pane.history.erase(pane.history.begin() + static_cast<std::ptrdiff_t>(pane.here) + 1,
                           pane.history.end());
    }
    // A name in the trash may be another item's by the time it is shown again.
    pane.history.push_back({.folder = shown->path(),
                            .cursor = cursor != nullptr && !shown->is_trash() ? cursor->name : ""});
    if (pane.history.size() > kHistorySize) {
        pane.history.erase(pane.history.begin());
    }
    pane.here = pane.history.size() - 1;
    return true;
}

void Browser::back() { travel(-1); }

void Browser::forward() { travel(1); }

void Browser::travel(int direction) {
    if (pane().traveling) {
        return;  // the step that way is still being looked at
    }
    note_location();  // the cursor where it is now
    quick_look_.close();
    look_ahead(direction, {});
}

void Browser::look_ahead(int direction, std::vector<std::string> gone) {
    if (direction < 0 ? pane().here == 0 : pane().here + 1 >= pane().history.size()) {
        report_gone(gone);  // nothing left that way: it stays where it was
        return;
    }
    const std::size_t next = direction < 0 ? pane().here - 1 : pane().here + 1;
    const std::filesystem::path folder = pane().history[next].folder;
    auto look = [folder](const core::CancelToken& /*token*/) { return step_gone(folder); };
    auto went = [this, alive = alive_, direction, next, serial = pane().serial, here = pane().here,
                 steps = pane().history.size(), gone = std::move(gone)](bool step_is_gone) mutable {
        if (!*alive) {
            return;
        }
        --looking_;
        Pane* const from = pane_numbered(serial);
        if (from == nullptr) {
            return;  // closed meanwhile
        }
        from->traveling = false;
        if (from != &pane() || pane().here != here || pane().history.size() != steps) {
            return;  // moved meanwhile
        }
        if (!step_is_gone) {
            arrive(next);
            report_gone(gone);
            return;
        }
        gone.push_back(pane().history[next].folder.filename().string());
        pane().history.erase(pane().history.begin() + static_cast<std::ptrdiff_t>(next));
        if (direction < 0) {
            --pane().here;
        }
        look_ahead(direction, std::move(gone));
    };
    pane().traveling = true;
    ++looking_;
    // On the lane of the disk that is looked at: a dead share must not hold up the others.
    const std::filesystem::path real =
        fs::is_search(folder) ? fs::search_place(folder).root : folder;
    watcher_.probe(real, std::move(look), std::move(went));
}

void Browser::arrive(std::size_t step_index) {
    pane().here = step_index;
    const Step step = pane().history[step_index];  // go_to() notes the cursor it finds there
    go_to(step.folder, step.cursor);
    if (const std::shared_ptr<Folder> shown = current_folder();
        shown && !step.cursor.empty() &&
        (shown->cursor_entry() == nullptr || shown->cursor_entry()->name != step.cursor)) {
        shown->select_name(step.cursor);
    }
    pane().history[step_index].cursor = step.cursor;
}

void Browser::report_gone(const std::vector<std::string>& names) {
    if (!names.empty()) {
        show_message(names.size() == 1
                         ? core::trf("{} no longer exists", names.front())
                         : core::trnf("{} folders no longer exist", "{} folders no longer exist",
                                      names.size(), names.size()),
                     true);
    }
}

void Browser::set_list_size(std::size_t index) {
    pane().columns.set_list_size(index);
    pane().details.set_list_size(index);
}

void Browser::set_grid_size(std::size_t index) { pane().grid.set_size_index(index); }

std::size_t Browser::grid_index(std::int32_t pixels) {
    const auto* found = std::ranges::find(kGridIconSizes, pixels);
    return found == kGridIconSizes.end() ? kUsualGridSize
                                         : static_cast<std::size_t>(found - kGridIconSizes.begin());
}

void Browser::set_sort(fs::SortKey key, bool descending) {
    for_each_pane([key, descending](Pane& each) { order_pane(each, key, descending); });
}

void Browser::order_pane(Pane& pane, fs::SortKey key, bool descending) {
    pane.details.set_sort(key, descending);
    pane.columns.set_order(pane.details.order());
    pane.grid.set_order(pane.details.order());
}

void Browser::choose_sort(fs::SortKey key, bool descending) {
    chosen_sort_ = key;
    chosen_descending_ = descending;
    if (!per_folder_) {
        set_sort(key, descending);
        return;
    }
    // The pane shown, the others on its folder, and those where the folder has no order of its
    // own.
    const std::shared_ptr<Folder> shown = current_folder();
    Pane* const active_pane = &pane();
    for_each_pane([&](Pane& each) {
        const std::shared_ptr<Folder> folder = folder_of(each);
        if (&each == active_pane || !folder || folder_views_.find(folder->path()) == nullptr ||
            (shown && folder->path() == shown->path())) {
            order_pane(each, key, descending);
        }
    });
    remember_folder_view();
}

void Browser::choose_mode(Mode mode) {
    pane().chosen = mode;
    set_mode(mode);
    remember_folder_view();
}

void Browser::set_alternate_rows(bool on) {
    if (on == alternate_rows_) {
        return;
    }
    alternate_rows_ = on;
    for_each_pane([on](Pane& each) { each.details.set_alternate_rows(on); });
    redraw_();
}

void Browser::set_per_folder(bool on) {
    if (on == per_folder_) {
        return;
    }
    if (on) {
        for_each_pane([](Pane& each) { each.chosen = each.mode; });
        chosen_sort_ = sort_order().key;
        chosen_descending_ = sort_order().descending;
        per_folder_ = true;
        if (const std::shared_ptr<Folder> folder = current_folder()) {
            take_folder_view(folder->path(), true);  // the others as they are opened
        }
    } else {
        per_folder_ = false;
        set_sort(chosen_sort_, chosen_descending_);
        set_mode(pane().chosen);
        for_each_pane([](Pane& each) { each.chosen = each.mode; });
    }
    redraw_();
}

bool Browser::has_folder_view() const {
    const std::shared_ptr<Folder> folder = current_folder();
    return per_folder_ && folder && !is_virtual(*folder) &&
           folder_views_.find(folder->path()) != nullptr;
}

void Browser::forget_folder_view() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!per_folder_ || !folder) {
        return;
    }
    folder_views_ = folder_views_.without(folder->path());
    take_folder_view(folder->path(), true);
}

Browser::Mode Browser::mode_for(const Pane& pane, const std::filesystem::path& folder) const {
    if (!per_folder_) {
        return pane.mode;
    }
    const State::FolderView* own = folder_views_.find(folder);
    return own != nullptr ? static_cast<Mode>(own->mode) : pane.chosen;
}

void Browser::take_folder_view(const std::filesystem::path& folder, bool shown) {
    if (!per_folder_) {
        return;
    }
    const State::FolderView* own = folder_views_.find(folder);
    const fs::SortKey key = own != nullptr ? own->sort_key : chosen_sort_;
    const bool descending = own != nullptr ? own->sort_descending : chosen_descending_;
    if (sort_order().key != key || sort_order().descending != descending) {
        order_pane(pane(), key, descending);
    }
    // Without the pointer's replay that set_mode() makes: the next motion finds the view.
    if (const Mode mode = mode_for(pane(), folder);
        shown && mode != pane().mode && current_folder()) {
        if (pointer_target_ == Target::view) {
            view_pointer({.kind = ui::PointerEvent::Kind::leave}, Clock::now());
        }
        show_mode(mode);
    }
}

void Browser::remember_folder_view() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!per_folder_ || !folder || is_virtual(*folder)) {
        return;  // no path of its own to keep
    }
    folder_views_ = folder_views_.with({.folder = folder->path(),
                                        .mode = static_cast<State::Mode>(pane().mode),
                                        .sort_key = sort_order().key,
                                        .sort_descending = sort_order().descending});
}

MenuItem Browser::sort_menu() {
    const fs::SortOrder& now = sort_order();
    MenuItem sort;
    sort.id = "sort";
    sort.label = core::tr("Sort By");
    sort.submenu = true;
    sort.separator = true;
    const auto choice = [](std::string id, std::string label, bool checked,
                           std::function<void()> action, bool separator = false) {
        MenuItem item;
        item.id = std::move(id);
        item.label = std::move(label);
        item.radio = true;
        item.checked = checked;
        item.separator = separator;
        item.action = std::move(action);
        return item;
    };

    struct Key {
        fs::SortKey key;
        const char* id;
        const char* label;
    };

    constexpr std::array<Key, 5> sort_keys{{
        {.key = fs::SortKey::name, .id = "sort:name", .label = core::translatable("Name")},
        {.key = fs::SortKey::size, .id = "sort:size", .label = core::translatable("Size")},
        {.key = fs::SortKey::modified,
         .id = "sort:modified",
         .label = core::translatable("Modified")},
        {.key = fs::SortKey::type, .id = "sort:type", .label = core::translatable("Type")},
        {.key = fs::SortKey::folder, .id = "sort:folder", .label = core::translatable("Folder")},
    }};
    const std::shared_ptr<Folder> folder = current_folder();
    const fs::SortKey shown = shown_sort(now, folder.get());
    for (const Key& choice_of : sort_keys) {
        if (choice_of.key == fs::SortKey::folder && !(folder && folder->is_search())) {
            continue;
        }
        sort.children.push_back(
            choice(choice_of.id, core::tr(choice_of.label), shown == choice_of.key,
                   [this, key = choice_of.key] { choose_sort(key, sort_order().descending); }));
    }
    sort.children.push_back(choice(
        "sort:ascending", core::tr("Ascending"), !now.descending,
        [this] { choose_sort(sort_order().key, false); }, true));
    sort.children.push_back(choice("sort:descending", core::tr("Descending"), now.descending,
                                   [this] { choose_sort(sort_order().key, true); }));
    if (has_folder_view()) {
        MenuItem forget;
        forget.id = "forget_folder_view";
        forget.label = core::tr("Forget This Folder's View");
        forget.separator = true;
        forget.action = [this] { forget_folder_view(); };
        sort.children.push_back(std::move(forget));
    }
    return sort;
}

void Browser::set_show_hidden(bool show) {
    show_hidden_ = show;
    sidebar_.set_show_hidden(show);
    for_each_pane([show](Pane& each) {
        each.columns.set_show_hidden(show);
        each.grid.set_show_hidden(show);
        each.details.set_show_hidden(show);
    });
    show_message(show ? core::tr("Hidden files shown") : core::tr("Hidden files hidden"), false);
    redraw_();
}

void Browser::set_info_visible(bool visible) {
    info_visible_ = visible;
    for_each_pane([visible](Pane& each) {
        each.grid.set_info_visible(visible);
        each.details.set_info_visible(visible);
    });
    redraw_();
}

void Browser::set_sidebar_visible(bool visible) {
    if (visible == sidebar_visible_) {
        return;
    }
    sidebar_visible_ = visible;
    if (!visible) {
        sidebar_.set_focused(false);
        if (pointer_target_ == Target::sidebar) {
            send_pointer(Target::sidebar, {.kind = ui::PointerEvent::Kind::leave}, Clock::now());
            pointer_target_ = Target::view;
            button_held_ = false;
        }
    }
    redraw_();
}

// The remembered mode is the browser's, by value.
static_assert(static_cast<int>(State::Mode::columns) == static_cast<int>(Browser::Mode::columns) &&
              static_cast<int>(State::Mode::grid) == static_cast<int>(Browser::Mode::grid) &&
              static_cast<int>(State::Mode::details) == static_cast<int>(Browser::Mode::details));

State Browser::state() const {
    State state;
    state.mode = static_cast<State::Mode>(per_folder_ ? pane().chosen : pane().mode);
    state.show_hidden = show_hidden_;
    state.sidebar_visible = sidebar_visible_;
    state.sidebar_width = sidebar_.width();
    state.info_visible = info_visible_;
    state.info_width = info_pane_.width();
    state.info_expanded = info_pane_.expanded();
    state.sort_key = per_folder_ ? chosen_sort_ : sort_order().key;
    state.sort_descending = per_folder_ ? chosen_descending_ : sort_order().descending;
    state.details_widths = pane().details.widths();
    state.list_size = pane().details.list_size();
    state.grid_icon = static_cast<std::int32_t>(pane().grid.icon_size());
    state.palette_recent = palette_recent_;
    state.folder_views = folder_views_;
    state.sidebar_menu = sidebar_menu_;
    state.extra_trashes = extra_trashes_;
    const bool save_tabs =
        tabs_.size() > 1 ||
        (tabs_.size() == 1 && tabs_.at(0).secondary != nullptr && !tabs_.at(0).split_by_option);
    if (save_tabs) {
        for (std::size_t i = 0; i < tabs_.size() && i < State::kMaxTabs; ++i) {
            const Tab& each = tabs_.at(i);
            const std::shared_ptr<Folder> left = folder_of(*each.primary);
            const std::shared_ptr<Folder> right =
                each.secondary ? folder_of(*each.secondary) : nullptr;
            const bool left_ok = left && !is_virtual(*left);
            const bool right_ok = right && !is_virtual(*right);
            if (!left_ok && !right_ok) {
                continue;
            }
            if (i == active_) {
                state.shown_tab = state.tabs.size();
            }
            if (left_ok) {
                state.tabs.push_back(tab_of(each));
            } else {
                const State::Tab::Split kept = split_of(*each.secondary);
                state.tabs.push_back({
                    .folder = kept.folder,
                    .mode = kept.mode,
                    .root = kept.root,
                    .cursor = kept.cursor,
                    .list_size = kept.list_size,
                    .grid_icon = kept.grid_icon,
                    .split = std::nullopt,
                    .split_fraction = kDefaultSplitFraction,
                    .split_active = false,
                });
            }
        }
    }
    return state;
}

State::Tab::Split Browser::split_of(const Pane& pane) const {
    const std::shared_ptr<Folder> folder = folder_of(pane);
    State::Tab::Split saved{
        .folder = folder ? folder->path() : std::filesystem::path{},
        .mode = static_cast<State::Mode>(per_folder_ ? pane.chosen : pane.mode),
        .root = {},
        .cursor = {},
        .list_size = {},
        .grid_icon = {},
    };
    if (pane.mode == Mode::columns && pane.columns.column_count() > 0 &&
        !pane.columns.column(0).folder().is_search()) {
        saved.root = pane.columns.column(0).folder().path();
    }
    if (const fs::Entry* entry = folder ? folder->cursor_entry() : nullptr;
        entry != nullptr && !folder->is_trash()) {
        saved.cursor = entry->name;
    }
    saved.list_size = pane.details.list_size();
    saved.grid_icon = static_cast<std::int32_t>(pane.grid.icon_size());
    return saved;
}

State::Tab Browser::tab_of(const Tab& tab) const {
    const State::Tab::Split primary = split_of(*tab.primary);
    State::Tab out{
        .folder = primary.folder,
        .mode = primary.mode,
        .root = primary.root,
        .cursor = primary.cursor,
        .list_size = primary.list_size,
        .grid_icon = primary.grid_icon,
        .split = std::nullopt,
        .split_fraction = tab.split_fraction,
        .split_active = tab.secondary_active,
    };
    if (tab.secondary) {
        const std::shared_ptr<Folder> right = folder_of(*tab.secondary);
        if (right && !is_virtual(*right)) {
            out.split = split_of(*tab.secondary);
        }
    }
    return out;
}

void Browser::restore_pane(const std::filesystem::path& folder, Mode mode,
                           const std::filesystem::path& root, const std::string& cursor,
                           std::optional<std::size_t> list_size,
                           std::optional<std::int32_t> grid_icon, std::size_t window_list,
                           std::size_t window_grid) {
    pane().mode = mode;
    pane().chosen = pane().mode;
    pane().mode = mode_for(pane(), folder);
    if (columns_unfold_from_root(static_cast<State::Mode>(pane().mode), folder, root)) {
        take_folder_view(folder, false);
        // The columns unfold as they were, down to the cursor in the folder shown.
        pane().columns.reveal(root, cursor.empty() ? folder : folder / cursor);
    } else {
        open(folder);
        if (const std::shared_ptr<Folder> opened = current_folder(); opened && !cursor.empty()) {
            opened->select_name(cursor);
        }
    }
    set_list_size(list_size.value_or(window_list));
    set_grid_size(grid_icon ? grid_index(*grid_icon) : window_grid);
    note_location();
}

void Browser::restore_tab(const State::Tab& tab, std::size_t window_list, std::size_t window_grid) {
    Tab& target = tabs_.at(active_);
    target.secondary.reset();
    target.secondary_active = false;
    target.split_fraction = kDefaultSplitFraction;
    sync_pane_info(target);
    restore_pane(tab.folder, static_cast<Mode>(tab.mode), tab.root, tab.cursor, tab.list_size,
                 tab.grid_icon, window_list, window_grid);
    if (!pick_ && tab.split && is_restorable_folder(tab.split->folder)) {
        target.secondary = make_pane(target.primary.get());
        target.split_fraction =
            std::clamp(tab.split_fraction, kMinSplitFraction, kMaxSplitFraction);
        target.secondary_active = true;
        sync_pane_info(target);
        restore_pane(tab.split->folder, static_cast<Mode>(tab.split->mode), tab.split->root,
                     tab.split->cursor, tab.split->list_size, tab.split->grid_icon, window_list,
                     window_grid);
        target.secondary_active = tab.split_active;
    }
}

bool Browser::restore_tabs(const std::vector<State::Tab>& tabs, std::size_t shown,
                           const StartFolder& start) {
    // Tabs written before they had a zoom of their own take the window's (apply()).
    const std::size_t window_list = pane().details.list_size();
    const std::size_t window_grid = pane().grid.size_index();
    const RestoredTabs plan = restorable_tabs(tabs, shown);
    for (std::size_t i = 0; i < plan.tabs.size(); ++i) {
        const State::Tab& tab = *plan.tabs[i];
        if (i > 0) {
            add_pane(i);
        }
        active_ = i;
        restore_tab(tab, window_list, window_grid);
        const Tab& kept = tabs_.at(active_);
        drop_if_gone(kept.primary->serial, tab.folder, start);
        if (kept.secondary && tab.split) {
            drop_if_gone(kept.secondary->serial, tab.split->folder, start);
        }
    }
    active_ = std::min(plan.shown, tabs_.size() - 1);
    redraw_();
    return !plan.tabs.empty();
}

std::optional<std::pair<std::size_t, bool>> Browser::find_pane(std::uint64_t serial) const {
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_.at(i).primary->serial == serial) {
            return std::pair{i, false};
        }
        if (tabs_.at(i).secondary && tabs_.at(i).secondary->serial == serial) {
            return std::pair{i, true};
        }
    }
    return std::nullopt;
}

Pane* Browser::pane_numbered(std::uint64_t serial) const {
    const std::optional<std::pair<std::size_t, bool>> found = find_pane(serial);
    if (!found) {
        return nullptr;
    }
    return found->second ? tabs_.at(found->first).secondary.get()
                         : tabs_.at(found->first).primary.get();
}

void Browser::drop_if_gone(std::uint64_t serial, const std::filesystem::path& folder,
                           const StartFolder& start) {
    auto there = [folder](const core::CancelToken& /*token*/) { return folder_there(folder); };
    auto drop = [this, alive = alive_, serial, folder, start](bool found) {
        if (!*alive) {
            return;
        }
        --looking_;
        const std::optional<std::pair<std::size_t, bool>> where = find_pane(serial);
        if (found || !where) {
            return;  // there, or closed meanwhile
        }
        Tab& tab = tabs_.at(where->first);
        Pane* const restored = where->second ? tab.secondary.get() : tab.primary.get();
        // The folder itself, or where the columns stopped on the way to it.
        const std::shared_ptr<Folder> shown = folder_of(*restored);
        const std::filesystem::path inside =
            shown ? folder.lexically_relative(shown->path()) : std::filesystem::path{};
        if (inside.empty() || *inside.begin() == "..") {
            return;  // gone elsewhere meanwhile
        }
        if (where->second) {
            const bool active_tab = where->first == active_;
            if (active_tab) {
                if (tab.secondary_active) {
                    leave_pane();
                } else {
                    reset_split_drag();
                }
            }
            tab.secondary.reset();
            tab.secondary_active = false;
            sync_pane_info(tab);
            if (active_tab) {
                enter_pane();
            } else {
                redraw_();
            }
            return;
        }
        if (tab.secondary) {
            const bool active_tab = where->first == active_;
            if (active_tab) {
                if (!tab.secondary_active) {
                    leave_pane();
                } else {
                    reset_split_drag();
                }
            }
            tab.primary = std::move(tab.secondary);
            tab.secondary_active = false;
            sync_pane_info(tab);
            if (active_tab) {
                enter_pane();
            } else {
                redraw_();
            }
            return;
        }
        if (tabs_.size() > 1) {
            remove_tab(where->first, false);
        } else {
            open(start.folder);
            split_first_tab();
            if (start.opened) {
                start.opened();
            }
        }
    };
    ++looking_;
    watcher_.probe(folder, std::move(there), std::move(drop));
}

void Browser::apply(const State& state) {
    show_hidden_ = state.show_hidden;
    sidebar_.set_show_hidden(state.show_hidden);
    palette_recent_ = state.palette_recent;
    folder_views_ = state.folder_views;
    chosen_sort_ = state.sort_key;
    chosen_descending_ = state.sort_descending;
    sidebar_menu_ = state.sidebar_menu;
    if (state.extra_trashes != extra_trashes_) {
        set_extra_trashes(state.extra_trashes);
    }
    show_places();
    for_each_pane([&state](Pane& each) {
        each.columns.set_show_hidden(state.show_hidden);
        each.grid.set_show_hidden(state.show_hidden);
        each.details.set_show_hidden(state.show_hidden);
        each.details.set_widths(state.details_widths);
    });
    set_sidebar_visible(state.sidebar_visible);
    sidebar_.set_width(state.sidebar_width);
    set_info_visible(state.info_visible);
    info_pane_.set_width(state.info_width);
    info_pane_.set_expanded(state.info_expanded);
    set_sort(state.sort_key, state.sort_descending);
    set_list_size(state.list_size);
    set_grid_size(grid_index(state.grid_icon));
    const auto mode = static_cast<Mode>(state.mode);
    pane().chosen = mode;
    if (current_folder()) {
        set_mode(mode);
    } else {
        pane().mode = mode;  // open() shows the folder in it
    }
    redraw_();
}

void Browser::set_mode(Mode mode) {
    if (mode == pane().mode || !current_folder()) {
        return;
    }
    // The view that leaves forgets the pointer; the one that comes finds it where it is.
    const auto now = Clock::now();
    if (pointer_target_ == Target::view) {
        view_pointer({.kind = ui::PointerEvent::Kind::leave}, now);
    }
    show_mode(mode);
    if (pointer_inside_) {
        dispatch_pointer({.kind = ui::PointerEvent::Kind::motion, .x = pointer_x_, .y = pointer_y_},
                         now);
    }
}

void Browser::show_mode(Mode mode) {
    std::shared_ptr<Folder> folder = current_folder();
    if (pane().mode == Mode::columns) {
        pane().columns.suspend();
    }
    pane().mode = mode;
    switch (pane().mode) {
        case Mode::columns:
            pane().columns.show(std::move(folder));
            break;
        case Mode::grid:
            pane().grid.show(std::move(folder));
            break;
        case Mode::details:
            pane().details.show(std::move(folder));
            break;
    }
    redraw_();
}

void Browser::open_disk_usage(const std::filesystem::path& folder) {
    if (pick_ || folder.empty() || fs::is_trash(folder) || fs::is_search(folder)) {
        return;
    }
    menu_.close();
    palette_.close();
    quick_look_.close();
    shortcuts_.close();
    settings_.close();
    operations_panel_.close();
    disk_usage_panel_.open(folder);
}

void Browser::set_settings(SettingsHooks hooks) {
    hooks.reset_all = [this, reset = std::move(hooks.reset_all)] {
        confirm_.open(
            core::tr("Reset all settings?"),
            core::tr("Every key set here goes back to config.toml or its default."),
            core::tr("Reset"),
            [this, reset](bool confirmed) {
                if (confirmed && reset) {
                    reset();
                    settings_.clear_overrides();
                }
            },
            core::tr("settings.toml is deleted; config.toml stays as it is."));
    };
    hooks.open_file = [this](const std::filesystem::path& file) {
        std::error_code error;
        if (std::filesystem::is_regular_file(file, error)) {
            if (open_) {
                open_(file.parent_path(), {fs::Entry{.name = file.filename().string()}});
            }
        } else if (std::filesystem::is_directory(file.parent_path(), error)) {
            settings_.close();  // the folder to make it in
            go_to(file.parent_path(), {});
        } else {
            show_message(core::trf("{} does not exist", file.string()), true);
        }
    };
    settings_.set_hooks(std::move(hooks));
    status_bar_.set_settings_handler([this] { open_settings(); });
}

void Browser::open_settings() {
    if (pick_ || !settings_.available()) {
        return;
    }
    menu_.close();
    palette_.close();
    shortcuts_.close();
    path_entry_.close();
    disk_usage_panel_.close();
    operations_panel_.close();
    settings_.open();
}

void Browser::draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                   ui::IconSet& icons, Clock::time_point now) {
    idle_trim_.note_activity();
    const float sidebar_width = sidebar_visible_ ? sidebar_.width_in(bounds.width) : 0.0F;
    sidebar_drawn_ = sidebar_width > 0.0F;
    info_pane_.forget_layout();  // drawn again below by the view that shows it
    info_pane_.set_thumbnails_paused(quick_look_.is_open());
    if (!sidebar_drawn_ && sidebar_.focused()) {
        sidebar_.set_focused(false);  // no room for it: the keyboard goes back to the view
    }
    settle_found(now);
    const std::shared_ptr<Folder> folder = current_folder();
    const bool own_header = header_reserve_.has_value();
    header_ = sidebar_top_ = back_ = forward_ = {};
    if (sidebar_drawn_) {
        ui::Rect side{bounds.x, bounds.y, sidebar_width, bounds.height};
        if (own_header) {
            // The sidebar runs to the window's top: beside the header, only its colour.
            sidebar_top_ = {side.x, side.y, side.width, std::min(kTitleHeight, side.height)};
            renderer.fill_background(sidebar_top_, palette.surface_container_low);
            renderer.fill_rect({sidebar_top_.right() - (1.0F / renderer.scale()), sidebar_top_.y,
                                1.0F / renderer.scale(), sidebar_top_.height},
                               palette.outline_variant);
            side.y += sidebar_top_.height;
            side.height -= sidebar_top_.height;
        }
        sidebar_.draw(renderer, side, palette, icons,
                      folder ? folder->base() : std::filesystem::path{}, now);
    } else {
        sidebar_.not_drawn();
    }
    ui::Rect view{bounds.x + sidebar_width, bounds.y, bounds.width - sidebar_width, bounds.height};
    if (own_header && view.height > 0.0F) {
        header_ = {view.x, view.y, view.width, std::min(kTitleHeight, view.height)};
        renderer.fill_background(header_, palette.header);
        draw_navigation(renderer, header_, palette, icons);
        view.y += header_.height;
        view.height -= header_.height;
    }
    // Without the header, the path row comes under the tabs.
    const float path_row = own_header ? 0.0F : kTitleHeight;
    if (tabs_.size() > 1 && view.height > TabBar::kHeight + path_row) {
        tab_bar_.draw(renderer, {view.x, view.y, view.width, TabBar::kHeight}, palette, icons,
                      tab_titles(), active_, tabs_.at(active_).primary->serial,
                      tabs_.size() < kMaxTabs, now);
        view.y += TabBar::kHeight;
        view.height -= TabBar::kHeight;
    } else {
        tab_bar_.not_drawn();
    }
    // The path row: the header, or a row of its own under the tabs, back and forward first.
    const ui::Rect path_rect =
        own_header ? header_ : ui::Rect{view.x, view.y, view.width, kTitleHeight};
    if (!own_header && view.height > 0.0F) {
        draw_navigation(renderer, path_rect, palette, icons);
    }
    const float bar = std::min(StatusBar::kHeight, std::max(0.0F, view.height - path_row));
    // The file chooser's bar over the status bar.
    const float pick_bar =
        pick_ ? std::min(PickBar::kHeight, std::max(0.0F, view.height - path_row - bar)) : 0.0F;
    if (folder) {
        // The path field, while it is open, is drawn where the breadcrumb is; a folder changed
        // another way meanwhile gives the breadcrumb back.
        if (path_entry_.active() && folder->base() != path_entry_.shown()) {
            path_entry_.close();
        }
        const float left = forward_.right() + 2.0F;
        const float right = path_rect.right() - header_reserve_.value_or(0.0F);
        const ui::Rect row{left, path_rect.y, std::max(0.0F, right - left), kTitleHeight};
        if (path_entry_.active()) {
            path_entry_.draw(renderer, row, palette);
        } else {
            breadcrumb_.draw(renderer, row, palette, icons, *folder);
        }
        if (!own_header) {
            // Under back and forward too, as under the path.
            renderer.fill_rect({path_rect.x, path_rect.y + kTitleHeight - 1.0F, left - path_rect.x,
                                1.0F / renderer.scale()},
                               palette.outline_variant);
        }
        status_bar_.draw(renderer, {view.x, view.bottom() - bar, view.width, bar}, palette, icons,
                         *folder, static_cast<std::size_t>(pane().mode), !pick_, is_split());
        if (pick_bar > 0.0F) {
            pick_bar_.draw(renderer, {view.x, view.bottom() - bar - pick_bar, view.width, pick_bar},
                           palette, icons);
        }
    }
    if (own_header && header_.height > 0.0F) {
        renderer.fill_rect({header_.x, header_.bottom() - (1.0F / renderer.scale()), header_.width,
                            1.0F / renderer.scale()},
                           palette.outline_variant);
    }
    if (editor_.active() && !editor_.busy()) {
        // The entry went away meanwhile (another program): nothing left to rename. A new folder
        // not listed yet is still on its way: the cursor waits for it.
        const Folder& edited = *editor_.folder();
        if (!edited.cursor_pending() &&
            std::ranges::find(edited.entries(), editor_.slot().name, &fs::Entry::name) ==
                edited.entries().end()) {
            editor_.cancel();
        }
    }
    editor_.slot().rect.reset();  // the view places it again if it shows the name
    view_area_ = {view.x, view.y + path_row, view.width,
                  std::max(0.0F, view.height - path_row - bar - pick_bar)};
    follow_pick_cursor();
    draw_view(renderer, view_area_, palette, icons, now);
    draw_band(renderer, palette);
    editor_.draw(renderer, palette);
    if (overlay_open()) {
        status_bar_.dismiss_tooltip();
    } else {
        status_bar_.draw_tooltip(renderer, bounds, palette);
    }
    if (quick_look_.is_open()) {
        quick_look_.follow(current_folder(), now);  // entries may have moved or gone meanwhile
    }
    quick_look_.draw(renderer, bounds, palette, icons, now);
    shortcuts_.draw(renderer, bounds, palette, now);
    settings_.draw(renderer, bounds, palette, icons, now);
    menu_.draw(renderer, bounds, palette);
    palette_.draw(renderer, bounds, palette);
    // Under the questions, which take the keys first: what is seen is what answers.
    rename_panel_.draw(renderer, bounds, palette);
    disk_usage_panel_.draw(renderer, bounds, palette, icons, now);
    operations_panel_.draw(renderer, bounds, palette, icons, now);
    if (conflict_asks()) {
        conflict_.draw(renderer, bounds, palette);  // over panels and views
    }
    if (confirm_asks()) {
        confirm_.draw(renderer, bounds, palette);
    }
    network_auth_.draw(renderer, bounds, palette, now);
    passphrase_.draw(renderer, bounds, palette);
    quit_confirm_.draw(renderer, bounds, palette);  // last: over every other card
    if (thumbnails_) {
        thumbnails_->end_frame();
    }
    settle_landing();
}

void Browser::draw_pane(Pane& target, ui::Renderer& renderer, const ui::Rect& bounds,
                        const theme::Palette& palette, ui::IconSet& icons, Clock::time_point now) {
    renderer.push_clip(bounds);
    switch (target.mode) {
        case Mode::columns:
            target.columns.draw(renderer, bounds, palette, icons, now);
            break;
        case Mode::grid:
            target.grid.draw(renderer, bounds, palette, icons, now);
            break;
        case Mode::details:
            target.details.draw(renderer, bounds, palette, icons, now);
            break;
    }
    renderer.pop_clip();
}

bool Browser::info_fits() const {
    if (is_split()) {
        return view_width_ >= (2.0F * kMinSplitPaneWidth) + InfoPane::kMinWidth;
    }
    return pane().mode == Mode::columns || info_pane_.width_in(view_width_) > 0.0F;
}

void Browser::draw_view(ui::Renderer& renderer, const ui::Rect& bounds,
                        const theme::Palette& palette, ui::IconSet& icons, Clock::time_point now) {
    Tab& tab = tabs_.at(active_);
    view_width_ = bounds.width;
    if (!tab.secondary) {
        left_pane_area_ = {};
        right_pane_area_ = {};
        split_info_area_ = {};
        split_divider_x_ = -1.0F;
        split_info_edge_ = -1.0F;
        draw_pane(*tab.primary, renderer, bounds, palette, icons, now);
        info_pane_.end_frame();
        return;
    }
    float info_width = 0.0F;
    if (info_visible_ && info_fits()) {
        info_width = std::min(info_pane_.width(), bounds.width - (2.0F * kMinSplitPaneWidth));
        if (info_width < InfoPane::kMinWidth) {
            info_width = 0.0F;
        }
    }
    const ui::Rect panes_area{
        bounds.x,
        bounds.y,
        std::max(2.0F, bounds.width - info_width),
        bounds.height,
    };
    const float min_left = panes_area.width * kMinSplitFraction;
    const float max_left = panes_area.width * kMaxSplitFraction;
    const float left_width = std::clamp(std::round(panes_area.width * tab.split_fraction), min_left,
                                        std::max(min_left, max_left));
    left_pane_area_ = {panes_area.x, panes_area.y, std::max(1.0F, left_width), panes_area.height};
    split_divider_x_ = left_pane_area_.right();
    right_pane_area_ = {
        split_divider_x_,
        panes_area.y,
        std::max(1.0F, panes_area.right() - split_divider_x_),
        panes_area.height,
    };

    // Draw the inactive pane first so overlays or edit slots belong to the active pane.
    if (tab.secondary_active) {
        draw_pane(*tab.primary, renderer, left_pane_area_, palette, icons, now);
        draw_pane(*tab.secondary, renderer, right_pane_area_, palette, icons, now);
    } else {
        draw_pane(*tab.secondary, renderer, right_pane_area_, palette, icons, now);
        draw_pane(*tab.primary, renderer, left_pane_area_, palette, icons, now);
    }

    const ui::Rect& active_rect = tab.secondary_active ? right_pane_area_ : left_pane_area_;
    renderer.fill_rect({active_rect.x, active_rect.y, active_rect.width, kActivePaneBarHeight},
                       palette.primary);

    const float hairline = 1.0F / renderer.scale();
    const bool divider_grabbed = split_divider_drag_ || split_divider_hover_;
    const float divider_width = divider_grabbed ? 2.0F : hairline;
    renderer.fill_rect(
        {
            split_divider_x_ - (divider_grabbed ? 1.0F : 0.0F),
            panes_area.y,
            divider_width,
            panes_area.height,
        },
        divider_grabbed ? palette.primary : palette.outline_variant);

    if (info_width > 0.0F) {
        split_info_area_ = {panes_area.right(), bounds.y, info_width, bounds.height};
        split_info_edge_ = split_info_area_.x;
        if (const std::shared_ptr<Folder> active_folder = current_folder()) {
            info_pane_.draw(renderer, split_info_area_, palette, icons, *active_folder, now);
        }
        const bool info_grabbed = split_info_drag_.has_value() || split_info_edge_hover_;
        const float info_line = info_grabbed ? 2.0F : hairline;
        renderer.fill_rect(
            {split_info_edge_ - (info_grabbed ? 1.0F : 0.0F), bounds.y, info_line, bounds.height},
            info_grabbed ? palette.primary : palette.outline_variant);
    } else {
        split_info_area_ = {};
        split_info_edge_ = -1.0F;
        split_info_drag_.reset();
        split_info_edge_hover_ = false;
    }
    info_pane_.end_frame();
}

bool Browser::pane_animating(const Pane& target) {
    switch (target.mode) {
        case Mode::columns:
            return target.columns.animating();
        case Mode::grid:
            return target.grid.animating();
        case Mode::details:
            return target.details.animating();
    }
    return false;
}

bool Browser::animating() const {
    const Tab& tab = tabs_.at(active_);
    const bool view =
        pane_animating(*tab.primary) || (tab.secondary && pane_animating(*tab.secondary));
    return view || tab_bar_.animating() || info_pane_.animating() || sidebar_.animating() ||
           shortcuts_.animating() || settings_.animating() || quick_look_.animating(Clock::now()) ||
           disk_usage_panel_.animating() || operations_panel_.animating() ||
           network_auth_.animating();
}

bool Browser::pane_loading(const Pane& target) const {
    switch (target.mode) {
        case Mode::grid:
            return target.grid.loading() || (thumbnails_ && thumbnails_->loading());
        case Mode::details:
            return target.details.loading();
        case Mode::columns:
            break;
    }
    return target.columns.loading();
}

bool Browser::loading() const {
    if (finder_ && (finder_->scanning() || finder_->matching())) {
        return true;
    }
    if (disk_usage_panel_.scanning()) {
        return true;
    }
    if (operations_ > 0 || looking_ > 0 || menu_loads_ > 0 || transfers_pending() > 0 ||
        pick_asking_.has_value() || result_probing_ || quick_look_.loading() ||
        info_pane_.loading() || status_bar_.loading()) {
        return true;
    }
    const Tab& tab = tabs_.at(active_);
    return pane_loading(*tab.primary) || (tab.secondary && pane_loading(*tab.secondary));
}

void Browser::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    idle_trim_.note_activity();
    if (event.kind == ui::PointerEvent::Kind::press) {
        cancel_operation_result();
    }
    const bool button = event.kind == ui::PointerEvent::Kind::press ||
                        event.kind == ui::PointerEvent::Kind::release;
    if (button) {
        note_location();  // the cursor of the folder the click may leave
    }
    const bool waits = conflict_.is_open() && !conflict_asks();
    take_pointer(event, now);
    if (waits && conflict_asks()) {
        card_shown_at_ = now;
    }
    if (button) {
        note_location();
    }
    if (event.kind == ui::PointerEvent::Kind::leave) {
        // Someone else sets the shape now (the title bar, another window): send it again on
        // the way back.
        hover_cursor_ = ui::CursorShape::standard;
        shown_cursor_.reset();
        return;
    }
    hover_cursor_ = cursor_at(event.x, event.y);  // after the event: what it opened counts
    update_cursor();
}

std::function<void(ui::CursorShape)> Browser::resize_cursor() {
    return [this](ui::CursorShape shape) {
        resize_cursor_ = shape;
        update_cursor();
    };
}

void Browser::update_cursor() {
    const ui::CursorShape shape =
        resize_cursor_ != ui::CursorShape::standard ? resize_cursor_ : hover_cursor_;
    if (shape != shown_cursor_ && set_cursor_) {
        shown_cursor_ = shape;
        set_cursor_(shape);
    }
}

ui::CursorShape Browser::cursor_at(float x, float y) const {
    using Shape = ui::CursorShape;
    const auto hand = [](bool clickable) { return clickable ? Shape::pointer : Shape::standard; };
    // What takes the pointer first, as take_pointer() hands it out.
    if (quit_confirm_.is_open()) {
        return hand(quit_confirm_.clickable_at(x, y));
    }
    if (passphrase_.is_open()) {
        return hand(passphrase_.clickable_at(x, y));
    }
    if (network_auth_.is_open()) {
        return network_auth_.text_cursor_at(x, y) ? Shape::text
                                                  : hand(network_auth_.clickable_at(x, y));
    }
    if (conflict_asks()) {
        return hand(conflict_.clickable_at(x, y));
    }
    if (confirm_asks()) {
        return hand(confirm_.clickable_at(x, y));
    }
    if (rename_panel_.is_open()) {
        return rename_panel_.editable_at(x, y) ? Shape::text
                                               : hand(rename_panel_.clickable_at(x, y));
    }
    if (disk_usage_panel_.is_open()) {
        return hand(disk_usage_panel_.clickable_at(x, y));
    }
    if (operations_panel_.is_open()) {
        return hand(operations_panel_.clickable_at(x, y));
    }
    if (palette_.is_open()) {
        if (palette_.field_bounds().contains(x, y)) {
            return Shape::text;
        }
        return palette_.list_bounds().contains(x, y) ? Shape::pointer : Shape::standard;
    }
    if (settings_.is_open()) {
        return settings_.cursor_at(x, y);
    }
    if (menu_.is_open() || shortcuts_.is_open() || quick_look_.is_open()) {
        return Shape::standard;
    }
    if (editor_.active() && editor_.field().bounds().contains(x, y)) {
        return Shape::text;
    }
    if (sidebar_drawn_ && sidebar_.claims(x, y)) {
        return hand(sidebar_.clickable_at(x, y));
    }
    if (tab_bar_.claims(x, y)) {
        return hand(tab_bar_.clickable_at(x, y));
    }
    if (const int direction = navigation_at(x, y); direction != 0) {
        return hand(can_travel(direction));
    }
    if (breadcrumb_.claims(x, y)) {
        if (path_entry_.active()) {
            return path_entry_.claims(x, y) ? Shape::text : Shape::standard;
        }
        if (breadcrumb_.editable_at(x, y)) {
            return Shape::text;  // the folder shown: a click opens the path field
        }
        return hand(breadcrumb_.clickable_at(x, y));
    }
    if (status_bar_.claims(x, y)) {
        return hand(status_bar_.clickable_at(x, y));
    }
    if (pick_ && pick_bar_.claims(x, y)) {
        if (pick_bar_.editable_at(x, y)) {
            return Shape::text;
        }
        return hand(pick_bar_.clickable_at(x, y));
    }
    if (is_split()) {
        if (split_divider_drag_ || on_split_divider(x, y) || split_info_drag_ ||
            on_split_info_edge(x, y)) {
            return Shape::ew_resize;
        }
    }
    return hand(info_pane_.clickable_at(x, y));
}

bool Browser::overlay_open() const {
    return quit_confirm_.is_open() || passphrase_.is_open() || network_auth_.is_open() ||
           conflict_asks() || confirm_asks() || rename_panel_.is_open() ||
           disk_usage_panel_.is_open() || operations_panel_.is_open() || palette_.is_open() ||
           menu_.is_open() || shortcuts_.is_open() || settings_.is_open() || quick_look_.is_open();
}

void Browser::take_pointer(const ui::PointerEvent& event, Clock::time_point now) {
    if (event.kind == ui::PointerEvent::Kind::press) {
        found_after_.reset();
    }
    const bool has_overlay = overlay_open();
    if (has_overlay && pointer_target_ == Target::status_bar) {
        status_bar_.pointer({.kind = ui::PointerEvent::Kind::leave});
        pointer_target_ = Target::view;
    }
    if (event.kind == ui::PointerEvent::Kind::release && has_overlay) {
        // Taken by what the press opened (a menu from a right click): the button is up all the
        // same, and the next press finds its target again; a text field's drag ends.
        button_held_ = false;
        split_divider_drag_ = false;
        split_info_drag_.reset();
        band_press_.reset();
        end_band();
        pick_bar_.end_field_drag();
        editor_.end_field_drag();
        sidebar_.end_field_drag();
        palette_.end_field_drag();
        path_entry_.end_field_drag();
        rename_panel_.end_field_drag();
    }
    if (quit_confirm_.is_open()) {
        quit_confirm_.pointer(event);
        return;
    }
    if (passphrase_.is_open()) {
        passphrase_.pointer(event);
        return;
    }
    if (network_auth_.is_open()) {
        network_auth_.pointer(event, now);
        return;
    }
    if (conflict_asks()) {
        // The question first: nothing under it reacts. A press meant for what it came over is not
        // an answer.
        if (event.kind != ui::PointerEvent::Kind::press || now - card_shown_at_ >= kCardPause) {
            conflict_.pointer(event);
        }
        return;
    }
    if (confirm_asks()) {
        confirm_.pointer(event);
        return;
    }
    if (rename_panel_.is_open()) {
        rename_panel_.pointer(event);
        return;
    }
    if (disk_usage_panel_.is_open()) {
        disk_usage_panel_.pointer(event, now);
        return;
    }
    if (operations_panel_.is_open()) {
        operations_panel_.pointer(event, now);
        return;
    }
    if (settings_.is_open()) {
        // A click outside the card closes it; nothing under it reacts meanwhile.
        if (!settings_.pointer(event, now) && event.kind == ui::PointerEvent::Kind::press) {
            settings_.close();
        }
        if (event.kind != ui::PointerEvent::Kind::leave) {
            pointer_x_ = event.x;
            pointer_y_ = event.y;
        }
        return;
    }
    if (palette_.is_open()) {
        palette_.pointer(event);  // a click outside closes it and does nothing else
        if (event.kind != ui::PointerEvent::Kind::leave) {
            pointer_x_ = event.x;
            pointer_y_ = event.y;
        }
        return;
    }
    if (menu_.is_open()) {
        menu_.pointer(event);  // a click outside closes it and does nothing else
        if (event.kind != ui::PointerEvent::Kind::leave) {
            pointer_x_ = event.x;
            pointer_y_ = event.y;
        }
        return;
    }
    // While a name is edited, a press in its field is the field's; elsewhere it keeps the name,
    // then does what it does.
    if (editor_.pointer(event)) {
        return;
    }
    if (sidebar_.rename_pointer(event)) {
        return;  // the same for a bookmark's label
    }
    if (shortcuts_.is_open()) {
        // A click anywhere but on their scrollbar closes the shortcuts; the wheel scrolls them;
        // nothing under them reacts meanwhile.
        if (!shortcuts_.pointer(event, now) && event.kind == ui::PointerEvent::Kind::press) {
            shortcuts_.close();
        }
        if (event.kind != ui::PointerEvent::Kind::leave) {
            pointer_x_ = event.x;
            pointer_y_ = event.y;
        }
        return;
    }
    if (quick_look_.is_open()) {
        // Over the overlay: a click on a text page selects, elsewhere it closes; scrolling
        // moves a text page; the rest waits until it is gone.
        const bool taken = quick_look_.pointer(event, now);
        if (event.kind == ui::PointerEvent::Kind::press && !taken) {
            quick_look_.close();
        }
        if (event.kind != ui::PointerEvent::Kind::leave) {
            pointer_x_ = event.x;
            pointer_y_ = event.y;
        }
        return;
    }
    if (event.kind == ui::PointerEvent::Kind::leave) {
        pointer_inside_ = false;
    } else {
        pointer_inside_ = true;
        pointer_x_ = event.x;
        pointer_y_ = event.y;
    }
    if (event.kind == ui::PointerEvent::Kind::press &&
        (event.button == ui::PointerButton::back || event.button == ui::PointerButton::forward)) {
        activate_pane_at(event.x, event.y);
        path_entry_.close();  // going back or forward gives the breadcrumb back
        travel(event.button == ui::PointerButton::back ? -1 : 1);
        return;
    }
    if (event.kind == ui::PointerEvent::Kind::press) {
        info_pane_.deselect_sum();  // unless this press selects it again
    }
    dispatch_pointer(event, now);
}

bool Browser::on_split_divider(float x, float y) const {
    return is_split() && split_divider_x_ >= 0.0F && y >= view_area_.y && y < view_area_.bottom() &&
           std::abs(x - split_divider_x_) <= kSplitGrab;
}

bool Browser::on_split_info_edge(float x, float y) const {
    return is_split() && split_info_edge_ >= 0.0F && y >= view_area_.y && y < view_area_.bottom() &&
           std::abs(x - split_info_edge_) <= InfoPane::kEdgeGrab;
}

void Browser::split_divider_pointer(const ui::PointerEvent& event) {
    using Kind = ui::PointerEvent::Kind;
    const bool before_hover = split_divider_hover_;
    if (event.kind == Kind::leave) {
        split_divider_hover_ = false;
        split_divider_drag_ = false;
    } else if (event.kind == Kind::motion) {
        split_divider_hover_ = split_divider_drag_ || on_split_divider(event.x, event.y);
        if (split_divider_drag_) {
            const float total = left_pane_area_.width + right_pane_area_.width;
            if (total > 0.0F) {
                set_split_fraction((event.x - left_pane_area_.x) / total);
            }
        }
    } else if (event.kind == Kind::press && event.button == ui::PointerButton::left) {
        if (event.click_count == 2) {
            set_split_fraction(kDefaultSplitFraction);
            split_divider_drag_ = false;
        } else {
            split_divider_drag_ = true;
            split_divider_hover_ = true;
        }
    } else if (event.kind == Kind::release && event.button == ui::PointerButton::left) {
        split_divider_drag_ = false;
        split_divider_hover_ = on_split_divider(event.x, event.y);
    }
    if (split_divider_hover_ != before_hover) {
        redraw_();
    }
}

void Browser::split_info_pointer(const ui::PointerEvent& event, Clock::time_point now) {
    using Kind = ui::PointerEvent::Kind;
    const bool before_hover = split_info_edge_hover_;
    if (event.kind == Kind::leave) {
        split_info_edge_hover_ = false;
        split_info_drag_.reset();
    } else if (event.kind == Kind::motion) {
        split_info_edge_hover_ =
            split_info_drag_.has_value() || on_split_info_edge(event.x, event.y);
        if (split_info_drag_) {
            info_pane_.set_width(split_info_drag_->start_width +
                                 (split_info_drag_->start_x - event.x));
        }
    } else if (event.kind == Kind::scroll) {
        static_cast<void>(info_pane_.scroll(event, now));
    } else if (event.kind == Kind::press && event.button == ui::PointerButton::left) {
        if (on_split_info_edge(event.x, event.y)) {
            if (event.click_count == 2) {
                info_pane_.set_width(InfoPane::kWidth);
            } else {
                split_info_drag_ =
                    SplitInfoDrag{.start_x = event.x, .start_width = info_pane_.width()};
            }
            split_info_edge_hover_ = true;
        } else {
            static_cast<void>(info_pane_.click(event.x, event.y));
        }
    } else if (event.kind == Kind::release && event.button == ui::PointerButton::left) {
        split_info_drag_.reset();
        split_info_edge_hover_ = on_split_info_edge(event.x, event.y);
    }
    if (split_info_edge_hover_ != before_hover) {
        redraw_();
    }
}

void Browser::dispatch_pointer(const ui::PointerEvent& event, Clock::time_point now) {
    using Kind = ui::PointerEvent::Kind;
    if (event.kind == Kind::leave) {
        send_pointer(pointer_target_, event, now);
        pointer_target_ = Target::view;
        button_held_ = false;
        split_divider_drag_ = false;
        split_divider_hover_ = false;
        split_info_drag_.reset();
        split_info_edge_hover_ = false;
        band_press_.reset();
        end_band();
        return;
    }
    // While a button is held (a drag) the pointer stays with whoever took the press.
    if (!button_held_) {
        Target target = Target::view;
        if (sidebar_drawn_ && sidebar_.claims(event.x, event.y)) {
            target = Target::sidebar;
        } else if (tab_bar_.claims(event.x, event.y)) {
            target = Target::tabs;
        } else if (navigation_at(event.x, event.y) != 0) {
            target = Target::header;
        } else if (path_entry_.active() && breadcrumb_.claims(event.x, event.y)) {
            target = Target::path_entry;  // the field, and the margin beside it
        } else if (breadcrumb_.claims(event.x, event.y)) {
            target = Target::breadcrumb;
        } else if (status_bar_.claims(event.x, event.y)) {
            target = Target::status_bar;
        } else if (pick_ && pick_bar_.claims(event.x, event.y)) {
            target = Target::pick_bar;
        } else if (on_split_divider(event.x, event.y)) {
            target = Target::split_divider;
        } else if (is_split() && (on_split_info_edge(event.x, event.y) ||
                                  split_info_area_.contains(event.x, event.y))) {
            target = Target::split_info;
        }
        if (target != pointer_target_) {
            send_pointer(pointer_target_, {.kind = Kind::leave}, now);
            pointer_target_ = target;
        }
    }
    if (event.kind == Kind::press) {
        button_held_ = true;
        if (pointer_target_ != Target::sidebar && sidebar_.focused()) {
            sidebar_.set_focused(false);  // a click elsewhere takes the keyboard back
        }
        if (pointer_target_ == Target::view) {
            pick_bar_.set_name_focused(false);  // saving: the view has the keyboard now
            activate_pane_at(event.x, event.y);
        }
        if (path_entry_.active() && pointer_target_ != Target::path_entry) {
            path_entry_.close();  // a press elsewhere gives the breadcrumb back
        }
    } else if (event.kind == Kind::release) {
        button_held_ = false;
    } else if (event.kind == Kind::scroll && pointer_target_ == Target::view && !button_held_ &&
               !band_) {
        activate_pane_at(event.x, event.y);
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::middle &&
        pointer_target_ == Target::view) {
        // A middle click on a folder opens it in a new tab, behind the one shown; the views take
        // no middle clicks.
        if (const std::optional<ViewHit> hit = view_hit(event.x, event.y);
            hit && hit->folder && hit->entry && !hit->folder->is_trash()) {
            const std::vector<fs::Entry>& entries = hit->folder->entries();
            if (*hit->entry < entries.size() && entries[*hit->entry].is_directory()) {
                const fs::Entry& clicked = entries[*hit->entry];
                // On a selected folder: every selected folder, as "Open in New Tabs".
                std::vector<std::filesystem::path> folders;
                if (hit->folder->is_selected(clicked.name)) {
                    for (const fs::Entry& entry : entries) {
                        if (entry.is_directory() && hit->folder->is_selected(entry.name)) {
                            folders.push_back(hit->folder->path_of(entry));
                        }
                    }
                }
                if (folders.size() > 1) {
                    open_tabs(folders);
                } else {
                    open_tab_behind(hit->folder->path_of(clicked));
                }
            }
        }
        return;
    }
    if (event.kind == Kind::motion && press_ && dnd_.start && button_held_ &&
        pointer_target_ == Target::view &&
        std::hypot(event.x - press_->x, event.y - press_->y) >= kDragThreshold) {
        Press press = std::move(*press_);
        press_.reset();
        start_drag(std::move(press));
        return;
    }
    if (event.kind == Kind::motion && band_) {
        band_->x = event.x;
        band_->y = event.y;
        update_band();
        return;  // the views see nothing meanwhile (no hover)
    }
    if (event.kind == Kind::motion && band_press_ && button_held_ &&
        pointer_target_ == Target::view &&
        std::hypot(event.x - band_press_->x, event.y - band_press_->y) >= kDragThreshold) {
        start_band(event.x, event.y);
        return;
    }
    send_pointer(pointer_target_, event, now);
    if (event.kind == Kind::scroll && band_) {
        update_band();  // the list moved under it
    }
    if (event.kind == Kind::press) {
        press_.reset();
        band_press_.reset();
        end_band();
        if (pointer_target_ == Target::view && event.button == ui::PointerButton::left &&
            event.click_count == 1) {
            // On an entry's icon or name, selected by the press just handled, a drag may start;
            // on empty space, or beside the name, a band.
            if (std::optional<ViewHit> hit = view_hit(event.x, event.y);
                hit && hit->on_item && hit->entry && *hit->entry < hit->folder->entries().size()) {
                std::string name = hit->folder->entries()[*hit->entry].name;
                press_ = Press{
                    .x = event.x, .y = event.y, .hit = std::move(*hit), .name = std::move(name)};
            } else if (hit) {
                band_press_ = BandPress{.x = event.x,
                                        .y = event.y,
                                        .folder = std::move(hit->folder),
                                        .add = event.modifiers.ctrl};
            }
        }
    } else if (event.kind == Kind::release && event.button == ui::PointerButton::left) {
        if (press_) {
            press_->hit.folder->release_press();
            press_.reset();
        }
        if (band_press_) {
            band_press_->folder->release_press();
            band_press_.reset();
        }
        end_band(true);
    }
}

std::optional<BandLane> Browser::band_lane(const Folder& folder) const {
    switch (pane().mode) {
        case Mode::grid:
            return pane().grid.band_lane(folder);
        case Mode::details:
            return pane().details.band_lane(folder);
        case Mode::columns:
            break;
    }
    return pane().columns.band_lane(folder);
}

void Browser::start_band(float x, float y) {
    if (!band_press_) {
        return;
    }
    BandPress press = std::move(*band_press_);
    band_press_.reset();
    const std::optional<BandLane> lane = band_lane(*press.folder);
    if (!lane) {
        return;
    }
    std::vector<std::string> base;
    if (press.add) {
        base = press.folder->selected_names();
    }
    band_ = Band{.folder = std::move(press.folder),
                 .anchor_x = press.x - lane->area.x,
                 .anchor_y = press.y - lane->area.y + lane->offset,
                 .base = std::move(base),
                 .x = x,
                 .y = y,
                 .corners = {},
                 .selected = 0,
                 .cursor_before = {}};
    if (const fs::Entry* const cursor = band_->folder->cursor_entry()) {
        band_->cursor_before = cursor->name;
    }
    update_band();
}

void Browser::update_band() {
    if (!band_) {
        return;
    }
    Band& band = *band_;
    const std::optional<BandLane> lane = band_lane(*band.folder);
    if (!lane || lane->area.width <= 0.0F || lane->area.height <= 0.0F) {
        end_band();  // its folder is not shown any more
        return;
    }
    const ui::Rect& area = lane->area;
    const float x = std::clamp(band.x, area.x, area.right()) - area.x;
    const float y = std::clamp(band.y, area.y, area.bottom()) - area.y + lane->offset;
    const ui::Rect content{std::min(x, band.anchor_x), std::min(y, band.anchor_y),
                           std::abs(x - band.anchor_x), std::abs(y - band.anchor_y)};
    std::vector<std::size_t> touched;
    switch (pane().mode) {
        case Mode::grid:
            touched = pane().grid.band_entries(*band.folder, content);
            break;
        case Mode::details:
            touched = pane().details.band_entries(*band.folder, content);
            break;
        case Mode::columns:
            touched = pane().columns.band_entries(*band.folder, content);
            break;
    }
    band.folder->select_band(band.base, touched);
    band.selected = band.folder->selected_count();
    band.corners = band_corners(*band.folder, touched,
                                y > band.anchor_y || (y == band.anchor_y && x >= band.anchor_x),
                                x >= band.anchor_x);
    redraw_();
    // Beyond the top or the bottom of the list, it scrolls on its own.
    const bool beyond = band.y < area.y || band.y >= area.bottom();
    if (beyond && band_timer_ == 0) {
        band_timer_ = loop_.add_timer(std::chrono::milliseconds{16}, std::chrono::milliseconds{16},
                                      [this] { scroll_band(); });
    } else if (!beyond && band_timer_ != 0) {
        loop_.remove(band_timer_);
        band_timer_ = 0;
    }
}

void Browser::scroll_band() {
    const std::optional<BandLane> lane = band_ ? band_lane(*band_->folder) : std::nullopt;
    if (!lane) {
        end_band();
        return;
    }
    // Faster the farther the pointer is: a pixel a tick per 4 pixels beyond, up to 40.
    const float beyond =
        band_->y < lane->area.y ? band_->y - lane->area.y : band_->y - lane->area.bottom();
    const float step = std::clamp(beyond / 4.0F, -40.0F, 40.0F);
    const float pixels = step < 0.0F ? std::min(step, -2.0F) : std::max(step, 2.0F);
    Folder& folder = *band_->folder;
    switch (pane().mode) {
        case Mode::grid:
            pane().grid.band_scroll(folder, pixels);
            break;
        case Mode::details:
            pane().details.band_scroll(folder, pixels);
            break;
        case Mode::columns:
            pane().columns.band_scroll(folder, pixels);
            break;
    }
    update_band();
}

void Browser::end_band(bool let_go) {
    if (let_go && band_) {
        place_band_cursor(*band_);
    }
    loop_.remove(band_timer_);
    band_timer_ = 0;
    if (band_) {
        band_.reset();
        redraw_();
    }
}

std::pair<std::string, std::string> Browser::band_corners(const Folder& folder,
                                                          std::span<const std::size_t> touched,
                                                          bool down, bool right) const {
    const std::vector<fs::Entry>& list = folder.entries();
    if (touched.empty()) {
        return {};
    }
    // What a band touches is a rectangle of cells, row by row (one column in the lists, the last
    // row maybe short): the cursor goes to its corner on the pointer's side, the anchor for
    // Shift+click to the opposite one.
    const std::size_t columns =
        pane().mode == Mode::grid ? std::max<std::size_t>(pane().grid.columns(), 1) : 1;
    const auto [first, last] = std::ranges::minmax(touched);
    std::size_t left = columns - 1;
    std::size_t right_column = 0;
    for (const std::size_t row : touched) {
        left = std::min(left, row % columns);
        right_column = std::max(right_column, row % columns);
    }
    const auto corner = [&](bool bottom, bool at_right) {
        return std::min(
            (((bottom ? last : first) / columns) * columns) + (at_right ? right_column : left),
            last);
    };
    const std::size_t cursor = corner(down, right);
    const std::size_t anchor = corner(!down, !right);
    if (cursor >= list.size() || anchor >= list.size()) {
        return {};
    }
    return {list[cursor].name, list[anchor].name};
}

void Browser::place_band_cursor(const Band& band) {
    const auto& [cursor, anchor] = band.corners;
    const fs::Entry* const now = band.folder->cursor_entry();
    const std::optional<BandLane> lane = band_lane(*band.folder);
    // Not when a key moved the cursor or changed the selection meanwhile, nor in a folder no
    // longer shown.
    if (cursor.empty() || (now != nullptr ? now->name : std::string{}) != band.cursor_before ||
        band.folder->selected_count() != band.selected || !band.folder->is_selected(cursor) ||
        !band.folder->is_selected(anchor) || !lane || lane->area.width <= 0.0F ||
        lane->area.height <= 0.0F) {
        return;
    }
    band.folder->place_cursor(cursor, anchor);
}

void Browser::draw_band(ui::Renderer& renderer, const theme::Palette& palette) const {
    if (!band_) {
        return;
    }
    const std::optional<BandLane> lane = band_lane(*band_->folder);
    if (!lane) {
        return;
    }
    const ui::Rect& area = lane->area;
    const float left = area.x + band_->anchor_x;
    const float top = area.y + band_->anchor_y - lane->offset;
    const float x = std::clamp(band_->x, area.x, area.right());
    const float y = std::clamp(band_->y, area.y, area.bottom());
    renderer.push_clip(area);
    renderer.draw_box({std::min(left, x), std::min(top, y), std::abs(x - left), std::abs(y - top)},
                      // The text's colour: it shows over the selection it makes, which has
                      // the accent's.
                      {.fill = palette.on_surface.with_alpha(0.12F),
                       .radius = ui::Corners::all(3.0F),
                       .border_width = 1.5F,
                       .border = palette.on_surface.with_alpha(0.85F)});
    renderer.pop_clip();
}

void Browser::send_pointer(Target target, const ui::PointerEvent& event, Clock::time_point now) {
    switch (target) {
        case Target::view:
            view_pointer(event, now);
            break;
        case Target::split_divider:
            split_divider_pointer(event);
            break;
        case Target::split_info:
            split_info_pointer(event, now);
            break;
        case Target::sidebar:
            sidebar_.pointer(event, now);
            break;
        case Target::breadcrumb:
            breadcrumb_.pointer(event);
            break;
        case Target::path_entry:
            path_entry_.pointer(event);
            break;
        case Target::status_bar:
            status_bar_.pointer(event);
            break;
        case Target::pick_bar:
            pick_bar_.pointer(event);
            break;
        case Target::tabs:
            tab_bar_.pointer(event, now);
            break;
        case Target::header:
            navigation_pointer(event);
            break;
    }
}

void Browser::set_window_header(std::optional<float> reserve) {
    if (reserve != header_reserve_) {
        header_reserve_ = reserve;
        redraw_();
    }
}

bool Browser::window_drag_at(float x, float y) const {
    if (!header_reserve_ || quit_confirm_.is_open() || passphrase_.is_open() ||
        network_auth_.is_open() || conflict_asks() || confirm_asks() || rename_panel_.is_open() ||
        disk_usage_panel_.is_open() || operations_panel_.is_open() || palette_.is_open() ||
        menu_.is_open() || shortcuts_.is_open() || settings_.is_open() || quick_look_.is_open()) {
        return false;
    }
    if (sidebar_top_.contains(x, y)) {
        return true;
    }
    return header_.contains(x, y) && navigation_at(x, y) == 0 && !breadcrumb_.clickable_at(x, y) &&
           !breadcrumb_.editable_at(x, y) &&  // the folder shown opens the path field
           // The path field's row is the field's, the margin beside it included.
           !(path_entry_.active() && breadcrumb_.claims(x, y));
}

int Browser::navigation_at(float x, float y) const {
    if (back_.contains(x, y)) {
        return -1;
    }
    return forward_.contains(x, y) ? 1 : 0;
}

bool Browser::can_travel(int direction) const {
    const std::size_t here = pane().here;
    return direction < 0 ? here > 0 : here + 1 < pane().history.size();
}

void Browser::navigation_pointer(const ui::PointerEvent& event) {
    using Kind = ui::PointerEvent::Kind;
    const int at = event.kind == Kind::leave ? 0 : navigation_at(event.x, event.y);
    const int before_hovered = navigation_hovered_;
    const int before_pressed = navigation_pressed_;
    navigation_hovered_ = at;
    if (event.kind == Kind::leave) {
        navigation_pressed_ = 0;
    } else if (event.button == ui::PointerButton::left) {
        if (event.kind == Kind::press) {
            navigation_pressed_ = can_travel(at) ? at : 0;
        } else if (event.kind == Kind::release) {
            const int pressed = std::exchange(navigation_pressed_, 0);
            if (pressed != 0 && pressed == at) {
                travel(at);  // acts on release over it, as the window's buttons do
            }
        }
    }
    if (navigation_hovered_ != before_hovered || navigation_pressed_ != before_pressed) {
        redraw_();
    }
}

void Browser::draw_navigation(ui::Renderer& renderer, const ui::Rect& row,
                              const theme::Palette& palette, ui::IconSet& icons) {
    const float top = row.y + ((kTitleHeight - kNavigationSize) / 2.0F);
    back_ = {row.x + kNavigationGap, top, kNavigationSize, kNavigationSize};
    forward_ = {back_.right() + 2.0F, top, kNavigationSize, kNavigationSize};
    // The path follows close: its first step has a margin of its own.
    for (const int direction : {-1, 1}) {
        const ui::Rect& rect = direction < 0 ? back_ : forward_;
        const bool enabled = can_travel(direction);
        if (enabled && navigation_hovered_ == direction) {
            renderer.draw_box(
                rect, {.fill = navigation_pressed_ == direction ? palette.surface_bright
                                                                : palette.surface_container_highest,
                       .radius = ui::Corners::all(kNavigationSize / 2.0F)});
        }
        constexpr float icon = 16.0F;
        icons.draw(renderer, direction < 0 ? "chevron-left" : "chevron-right",
                   rect.x + ((kNavigationSize - icon) / 2.0F),
                   rect.y + ((kNavigationSize - icon) / 2.0F), icon,
                   enabled ? palette.on_surface_variant : palette.outline_variant);
    }
}

void Browser::go_to(const std::filesystem::path& folder, const std::string& child) {
    if (pane().mode == Mode::columns && mode_for(pane(), folder) == Mode::columns) {
        take_folder_view(folder, false);
        // The column that shows folder already has its cursor on child.
        if (!pane().columns.focus_folder(folder)) {
            if (!fs::is_search(folder)) {
                pane().columns.reveal(folder, child.empty() ? folder : folder / child);
            } else {
                pane().columns.open(folder);
                if (!child.empty()) {
                    pane().columns.focused_folder()->select_name(child);
                }
            }
        }
        redraw_();
    } else {
        open(folder);
        if (const std::shared_ptr<Folder> shown = current_folder(); shown && !child.empty()) {
            shown->select_name(child);
        }
    }
    note_location();
}

void Browser::open_path_entry(PathEntry::Opening opening) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    quick_look_.close();
    shortcuts_.close();
    settings_.close();
    sidebar_.set_focused(false);
    pick_bar_.set_name_focused(false);  // saving: the path field has the keyboard now
    path_entry_.open(folder->base(), show_hidden_, opening);
}

void Browser::open_connect_entry() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    quick_look_.close();
    shortcuts_.close();
    settings_.close();
    sidebar_.set_focused(false);
    pick_bar_.set_name_focused(false);
    path_entry_.open_empty(folder->base(), show_hidden_,
                           core::tr("smb://server/share, sftp://…, nextcloud://user@server"));
}

core::CancelToken Browser::list_for_entry(const std::filesystem::path& folder,
                                          std::function<void(PathEntry::Listing)> done) {
    // What a worker finds in folder: the entries, or the error. The split into folders and
    // files, which asks the engines (opens_as_folder), waits for the loop thread.
    struct Found {
        std::error_code error;
        std::vector<fs::Entry> entries;
    };

    return pool_.submit(
        core::Priority::visible,
        [folder, mime = mime_](const core::CancelToken& token) {
            Found found;
            std::vector<fs::Entry> entries;
            const fs::ReadResult read = fs::read_directory(
                folder, token, {.mime = mime, .sort_keys = false},
                [&entries](std::vector<fs::Entry> chunk) {
                    entries.insert(entries.end(), std::make_move_iterator(chunk.begin()),
                                   std::make_move_iterator(chunk.end()));
                });
            if (read.error == std::errc::not_a_directory && !token.cancelled()) {
                // The path goes through a file: an archive's folder, as the model opens it.
                if (const std::optional<fs::ArchiveLocation> where = fs::find_archive(folder)) {
                    const std::shared_ptr<const fs::ArchiveTree> tree = fs::archive_tree(
                        where->archive, mime.get(), [&token] { return token.cancelled(); });
                    if (const std::vector<fs::Entry>* inside = tree->folder(where->inner)) {
                        entries.assign(inside->begin(), inside->end());
                    } else {
                        found.error = std::make_error_code(std::errc::not_a_directory);
                    }
                } else {
                    found.error = std::make_error_code(std::errc::not_a_directory);
                }
            } else {
                found.error = read.error;
            }
            found.entries = std::move(entries);
            return found;
        },
        [this, alive = alive_, folder, done = std::move(done)](const Found& found) {
            if (!*alive) {
                return;
            }
            PathEntry::Listing listing;
            listing.folder = folder;
            listing.error = found.error;
            for (const fs::Entry& entry : found.entries) {
                // A link to a folder is a directory, as read_directory has it.
                if (entry.is_directory() || opens_as_folder(entry)) {
                    listing.folders.push_back(entry.name);
                } else {
                    listing.files.push_back(entry.name);
                }
            }
            std::ranges::sort(listing.folders);
            std::ranges::sort(listing.files);
            done(std::move(listing));
        });
}

std::optional<ViewHit> Browser::pane_hit(const Pane& target, float x, float y) {
    switch (target.mode) {
        case Mode::grid:
            return target.grid.hit(x, y);
        case Mode::details:
            return target.details.hit(x, y);
        case Mode::columns:
            break;
    }
    return target.columns.hit(x, y);
}

std::optional<ViewHit> Browser::view_hit(float x, float y) const {
    const Tab& tab = tabs_.at(active_);
    if (tab.secondary) {
        if (left_pane_area_.contains(x, y)) {
            return pane_hit(*tab.primary, x, y);
        }
        if (right_pane_area_.contains(x, y)) {
            return pane_hit(*tab.secondary, x, y);
        }
        return std::nullopt;
    }
    return pane_hit(*tab.primary, x, y);
}

void Browser::start_drag(Press press) {
    Folder& folder = *press.hit.folder;
    folder.forget_press();
    if (folder.is_trash()) {
        return;  // the trash only gives back (Restore)
    }
    const auto pressed = std::ranges::find(folder.entries(), press.name, &fs::Entry::name);
    if (pressed == folder.entries().end()) {
        return;  // gone since the press
    }
    const fs::Entry& entry = *pressed;
    std::vector<std::string> names = folder.is_selected(entry.name)
                                         ? folder.selected_names()
                                         : std::vector<std::string>{entry.name};
    fs::Entry typed = entry;
    typed.mime = folder.mime_of(entry);
    std::vector<std::filesystem::path> paths;
    paths.reserve(names.size());
    for (const std::string& name : names) {
        paths.push_back(folder.base() / name);
    }
    bool folders_only = true;
    for (const fs::Entry* const listed : named_entries(folder, names)) {
        if (!listed->is_directory()) {
            folders_only = false;
            break;
        }
    }
    const bool archive = folder.is_archive();
    drag_ = Drag{.directory = folder.base(),
                 .names = std::move(names),
                 .icon = std::string{fs::icon_name(folder.mime(), typed)},
                 .folders_only = folders_only && !archive,  // not to the sidebar
                 .from_archive = archive};
    // The view lets go of the press: the drag has the pointer now.
    send_pointer(Target::view, {.kind = ui::PointerEvent::Kind::leave}, Clock::now());
    button_held_ = false;
    const std::string lines = path_lines(paths);
    // Out of an archive the files are not on disk: other programs get their paths as text only;
    // dropped into Nordend they are extracted.
    std::vector<DragAndDrop::Format> formats{{std::string{kText}, lines}, {"text/plain", lines}};
    if (archive) {
        formats.emplace_back(std::string{kArchiveDrag}, std::string{});
    }
    if (!archive) {
        formats.insert(formats.begin(), {std::string{kUriList}, uri_list(paths)});
    }
    dnd_.start(std::move(formats));
    redraw_();
}

void Browser::drag_ended(bool dropped) {
    if (dropped && drag_ && !drag_->from_archive && !drag_->self_dropped && network_.keep_paths) {
        std::vector<std::filesystem::path> paths;
        paths.reserve(drag_->names.size());
        for (const std::string& name : drag_->names) {
            paths.push_back(drag_->directory / name);
        }
        network_.keep_paths(paths);
    }
    drag_.reset();
    show_drop_target(std::nullopt);
    stop_auto_scroll();
    end_hover(std::nullopt);
}

void Browser::draw_drag_icon(ui::Renderer& renderer, const ui::Rect& bounds,
                             const theme::Palette& palette, ui::IconSet& icons) const {
    renderer.draw_box(
        bounds,
        {.fill = palette.surface_container_high, .border_width = 1.0F, .border = palette.primary});
    if (!drag_) {
        return;
    }
    constexpr float icon_size = 20.0F;
    constexpr float text_size = 13.0F;
    const float left = bounds.x + 10.0F;
    icons.draw(renderer, drag_->icon, left, bounds.y + ((bounds.height - icon_size) / 2.0F),
               icon_size, palette.primary);
    const std::string label =
        drag_->names.size() == 1
            ? last_part(drag_->names.front())
            : core::trnf("{} item", "{} items", drag_->names.size(), drag_->names.size());
    const float text_x = left + icon_size + 8.0F;
    renderer.draw_text(label, text_x, bounds.y + ((bounds.height - text_size) / 2.0F) - 2.0F,
                       text_size, palette.on_surface,
                       std::max(1.0F, bounds.right() - 10.0F - text_x), ui::Ellipsis::middle);
}

std::optional<Browser::DropTarget> Browser::drop_target_at(float x, float y) const {
    if (sidebar_drawn_) {
        if (sidebar_.in_bookmark_zone(x, y)) {
            return DropTarget{.folder = {}, .mark = {}, .place = {}, .crumb = {}, .bookmark = true};
        }
        if (const fs::Place* const place = sidebar_.place_under(x, y)) {
            if (place->path.empty()) {
                return std::nullopt;  // a disk not mounted: nowhere to put anything yet
            }
            return DropTarget{.folder = place->path, .mark = {}, .place = place->path, .crumb = {}};
        }
        if (sidebar_.claims(x, y)) {
            return std::nullopt;
        }
    }
    // While the path field is open the steps are hidden: nothing drops onto what is not there.
    if (!path_entry_.active()) {
        if (const std::optional<std::filesystem::path> crumb = breadcrumb_.path_at(x, y)) {
            return DropTarget{.folder = *crumb, .mark = {}, .place = {}, .crumb = crumb};
        }
    }
    const std::optional<ViewHit> hit = view_hit(x, y);
    if (!hit || is_virtual(*hit->folder) || hit->folder->is_archive()) {
        return std::nullopt;
    }
    if (hit->entry && *hit->entry < hit->folder->entries().size()) {
        const fs::Entry& entry = hit->folder->entries()[*hit->entry];
        if (entry.is_directory()) {
            return DropTarget{.folder = hit->folder->path() / entry.name,
                              .mark = {.directory = hit->folder->path(), .name = entry.name},
                              .place = {},
                              .crumb = {}};
        }
    }
    return DropTarget{.folder = hit->folder->path(),
                      .mark = {.directory = hit->folder->path(), .name = {}},
                      .place = {},
                      .crumb = {}};
}

std::string Browser::refusal(const std::filesystem::path& folder,
                             const std::vector<std::filesystem::path>& paths) {
    if (fs::is_trash(folder)) {
        return {};
    }
    for (const std::filesystem::path& path : paths) {
        const std::filesystem::path inside = folder.lexically_relative(path);
        if (!inside.empty() && *inside.begin() != "..") {
            return core::trf("“{}” cannot go into itself", path.filename().string());
        }
    }
    if (std::ranges::all_of(paths, [&folder](const std::filesystem::path& path) {
            return path.parent_path() == folder;
        })) {
        return core::tr("Already here");
    }
    return {};
}

void Browser::show_drop_target(const std::optional<DropTarget>& target) {
    drop_to_ = target;
    DropMark mark = target ? target->mark : DropMark{};
    if (mark.directory != drop_mark_.directory || mark.name != drop_mark_.name) {
        drop_mark_ = std::move(mark);
        redraw_();
    }
    sidebar_.set_drop_target(target ? target->place : std::nullopt);
    sidebar_.set_bookmark_drop(target && target->bookmark);
    breadcrumb_.set_drop_target(target ? target->crumb : std::nullopt);
}

Browser::Carried Browser::carried() const {
    const std::vector<std::string> types = dnd_.types ? dnd_.types() : std::vector<std::string>{};
    Carried with{.files = std::ranges::find(types, kUriList) != types.end(),
                 .content = drag_ ? std::nullopt : drop_content(types),
                 .own = {}};
    if (drag_) {
        for (const std::string& name : drag_->names) {
            with.own.push_back(drag_->directory / name);
        }
    }
    return with;
}

std::optional<Browser::DropTarget> Browser::allowed_target(const Carried& with) {
    std::optional<DropTarget> target =
        hover_.landing ? landing_target() : drop_target_at(drop_x_, drop_y_);
    if (drag_) {
        if (target && (target->bookmark ? !drag_->folders_only
                                        : !refusal(target->folder, with.own).empty())) {
            target.reset();  // not there: nothing would happen, or it cannot be
        }
    } else if (!with.files &&
               (!with.content || (target && (target->bookmark || fs::is_trash(target->folder))))) {
        target.reset();  // a picture or text becomes a file: not in the trash nor the sidebar
    }
    return target;
}

void Browser::drop_event(const ui::DropEvent& event) {
    idle_trim_.note_activity();
    using Kind = ui::DropEvent::Kind;
    if (event.kind == Kind::enter || event.kind == Kind::drop) {
        cancel_operation_result();
    }
    const bool moved = event.x != drop_x_ || event.y != drop_y_;
    drop_x_ = event.x;
    drop_y_ = event.y;
    if (event.kind == Kind::leave) {
        show_drop_target(std::nullopt);
        stop_auto_scroll();
        stop_hover();
        if (!drag_) {
            end_hover(std::nullopt);  // the other program's drag may be over: nothing says so
        }
        return;
    }
    if (event.kind != Kind::drop) {
        move_drag();
        return;
    }
    Carried with = carried();
    // What is marked takes it, also when the list has changed under a still pointer.
    std::optional<DropTarget> target = moved ? allowed_target(with) : drop_to_;
    if (!moved && target && !hover_.landing && !target->mark.directory.empty()) {
        const std::optional<ViewHit> hit = view_hit(drop_x_, drop_y_);
        if (!hit || hit->folder->path() != target->mark.directory) {
            target.reset();  // another folder is shown there now
        }
    }
    show_drop_target(std::nullopt);
    stop_auto_scroll();
    end_hover(target);
    if (drag_) {
        drag_->self_dropped = true;
        if (dnd_.finish) {
            const bool move = dnd_.action && dnd_.action() == ui::kDndMove;
            dnd_.finish(event.drop, !move);
        }
        if (target && target->bookmark) {
            add_to_sidebar(std::move(with.own));
        } else if (target) {
            if (drag_->from_archive && fs::is_trash(target->folder)) {
                show_message(core::tr(kArchiveReadOnly), false);
            } else if (drag_->from_archive) {
                transfer_paths(target->folder, with.own, false, std::nullopt, true);
            } else {
                drop_paths(target->folder, std::move(with.own), drag_->directory, false);
            }
        }
        return;
    }
    if (!target || !dnd_.read || !dnd_.finish) {
        return;
    }
    const ForeignDrop drop{.number = event.drop,
                           .folder = target->folder,
                           .move = dnd_.action && dnd_.action() == ui::kDndMove};
    if (!with.files) {
        drop_without_files(drop, with.content, {}, 0);
        return;
    }
    ++operations_;
    dnd_.read(drop.number, std::string{kUriList},
              [this, alive = alive_, drop, bookmark = target->bookmark,
               content = with.content](const std::optional<std::string>& data) {
                  if (!*alive) {
                      return;
                  }
                  --operations_;
                  if (!data) {
                      end_drop(drop, false);
                      show_message(core::tr("Nothing could be read from the drop"), false);
                      return;
                  }
                  ClipboardFiles dropped = parse_uri_list(*data);
                  if (dropped.paths.empty()) {
                      drop_without_files(drop, bookmark ? std::nullopt : content,
                                         bookmark ? std::vector<std::string>{} : dropped.web,
                                         dropped.refused);
                      return;
                  }
                  end_drop(drop, true);
                  if (bookmark) {
                      add_to_sidebar(std::move(dropped.paths));
                  } else {
                      drop_paths(drop.folder, std::move(dropped.paths), {}, drop.move);
                  }
              });
}

void Browser::move_drag() {
    const Carried with = carried();
    const std::optional<DropTarget> target = allowed_target(with);
    show_drop_target(target);
    if (dnd_.accept) {
        if (!target) {
            dnd_.accept(std::nullopt, 0, 0);
        } else if (drag_) {
            dnd_.accept(std::string{kUriList}, ui::kDndCopy, ui::kDndCopy);  // decided at the drop
        } else if (!with.files && with.content) {
            // Copied only: a program that saw it moved could take its text back.
            dnd_.accept(with.content->type, ui::kDndCopy, ui::kDndCopy);
        } else if (target->bookmark) {
            dnd_.accept(std::string{kUriList}, ui::kDndCopy, ui::kDndCopy);
        } else {
            const std::uint32_t allowed = dnd_.source_actions ? dnd_.source_actions() : 0;
            dnd_.accept(std::string{kUriList}, ui::kDndCopy | (allowed & ui::kDndMove),
                        ui::kDndCopy);
        }
    }
    // Near the top or the bottom of the view, it scrolls (excluding the shared info pane).
    float notches = 0.0F;
    const bool in_panes = is_split() ? (left_pane_area_.contains(drop_x_, drop_y_) ||
                                        right_pane_area_.contains(drop_x_, drop_y_))
                                     : (drop_x_ >= view_area_.x && drop_x_ < view_area_.right());
    if (in_panes) {
        if (drop_y_ >= view_area_.y && drop_y_ < view_area_.y + kAutoScrollEdge) {
            notches = -0.3F;
        } else if (drop_y_ < view_area_.bottom() &&
                   drop_y_ >= view_area_.bottom() - kAutoScrollEdge) {
            notches = 0.3F;
        }
    }
    if (hover_.landing) {
        notches = 0.0F;  // what is under the pointer stays there
    }
    auto_scroll_ = notches;
    if (notches == 0.0F) {
        stop_auto_scroll();
    } else if (auto_scroll_timer_ == 0) {
        auto_scroll_timer_ =
            loop_.add_timer(std::chrono::milliseconds{0}, std::chrono::milliseconds{40},
                            [this] { scroll_near_edge(); });
    }
    follow_hover();
}

std::optional<Browser::DropContent> Browser::drop_content(const std::vector<std::string>& types) {
    if (std::ranges::find(types, kArchiveDrag) != types.end() ||
        std::ranges::find(types, kPasswordHint) != types.end()) {
        return std::nullopt;
    }
    // Pictures as browsers offer them, the lossless first.
    static constexpr std::array<std::string_view, 7> kImageTypes{
        "image/png",  "image/webp", "image/jpeg", "image/gif",
        "image/avif", "image/jxl",  "image/tiff"};
    for (const std::string_view type : kImageTypes) {
        if (std::ranges::find(types, type) != types.end()) {
            return DropContent{.type = std::string{type}, .kind = fs::Saving::image};
        }
    }
    for (const std::string_view type : kTextTypes) {
        if (std::ranges::find(types, type) != types.end()) {
            return DropContent{.type = std::string{type}, .kind = fs::Saving::text};
        }
    }
    return std::nullopt;
}

void Browser::drop_without_files(const ForeignDrop& drop, const std::optional<DropContent>& content,
                                 const std::vector<std::string>& web, std::size_t refused) {
    const bool savable = !fs::is_trash(drop.folder);
    if (savable && content && (content->kind == fs::Saving::image || web.empty())) {
        save_drop(drop, *content);
        return;
    }
    if (!savable || web.empty()) {
        end_drop(drop, false);
        show_message(refused > 0 ? core::tr("Only files can be dropped")
                                 : core::tr("Nothing could be read from the drop"),
                     false);
        return;
    }
    std::string text;
    for (const std::string& address : web) {
        text += address;
        text += '\n';
    }
    end_drop(drop, true);  // all of it is here already
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [folder = drop.folder, text = std::move(text),
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            if (std::optional<fs::Saved> unmounted = unmounted_drop(folder)) {
                return std::move(*unmounted);
            }
            // TRANSLATORS: the name of a file made from text dropped from another program.
            return fs::save_text(
                folder, text,
                fs::default_name(core::trc("file name", "Dropped text"), "Dropped text"),
                mountinfo);
        },
        [this, alive = alive_, folder = drop.folder,
         dropped = Folder::PickClock::now()](const fs::Saved& saved) {
            if (*alive) {
                --operations_;
                content_saved(folder, saved, dropped, ContentSource::drop);
            }
        });
}

void Browser::save_drop(const ForeignDrop& drop, const DropContent& content) {
    const int fd = dnd_.receive ? dnd_.receive(drop.number, content.type) : -1;
    save_content(drop.folder, fd, content.kind, ContentSource::drop,
                 [this, drop](bool saved) { end_drop(drop, saved); });
}

void Browser::save_content(const std::filesystem::path& folder, int fd, fs::Saving kind,
                           ContentSource from, std::function<void(bool saved)> finish) {
    if (fd < 0) {
        if (finish) {
            finish(false);
        }
        show_message(from == ContentSource::clipboard
                         ? core::tr("The clipboard could not be read")
                         : core::tr("Nothing could be read from the drop"),
                     false);
        return;
    }
    // Closed with the job, even one dropped before it ran.
    const auto source = std::make_shared<const OwnedFd>(fd);
    std::string stem;
    if (from == ContentSource::clipboard) {
        if (kind == fs::Saving::image) {
            // TRANSLATORS: the name of a file made from a picture pasted from another program.
            stem = fs::default_name(core::trc("file name", "Pasted image"), "Pasted image");
        } else {
            // TRANSLATORS: the name of a file made from text pasted from another program.
            stem = fs::default_name(core::trc("file name", "Pasted text"), "Pasted text");
        }
    } else if (kind == fs::Saving::image) {
        // TRANSLATORS: the name of a file made from a picture dropped from another program.
        stem = fs::default_name(core::trc("file name", "Dropped image"), "Dropped image");
    } else {
        // TRANSLATORS: the name of a file made from text dropped from another program.
        stem = fs::default_name(core::trc("file name", "Dropped text"), "Dropped text");
    }
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [folder, source, stem = std::move(stem), kind, limits = save_limits_,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& token) {
            if (std::optional<fs::Saved> unmounted = unmounted_drop(folder)) {
                return std::move(*unmounted);
            }
            return fs::save_stream(folder, source->fd, stem, kind, token, limits, mountinfo);
        },
        [this, alive = alive_, folder, from, finish = std::move(finish),
         started = Folder::PickClock::now()](const fs::Saved& saved) {
            if (!*alive) {
                return;
            }
            --operations_;
            if (finish) {
                finish(saved.problem == fs::SaveProblem::none);
            }
            content_saved(folder, saved, started, from);
        });
}

void Browser::end_drop(const ForeignDrop& drop, bool saved) const {
    dnd_.finish(drop.number, saved && !drop.move);
}

void Browser::content_saved(const std::filesystem::path& folder, const fs::Saved& saved,
                            Folder::PickClock::time_point started, ContentSource from) {
    const bool clipboard = from == ContentSource::clipboard;
    switch (saved.problem) {
        case fs::SaveProblem::none:
            select_arrived_in_active_tab(folder, {saved.name}, started);
            // As a copy, of what the program had: Ctrl+Z trashes it, changed since or not.
            record({.kind = FileOperation::Kind::copy,
                    .items = {{.from = {}, .to = folder / saved.name}},
                    .modes = {}},
                   Purpose::user, false);
            recheck_results({folder / saved.name});
            return;
        case fs::SaveProblem::empty:
            show_message(clipboard ? core::tr("The clipboard could not be read")
                                   : core::tr("Nothing could be read from the drop"),
                         false);
            return;
        case fs::SaveProblem::too_large: {
            const std::size_t mib = save_limits_.max_bytes >> 20U;
            show_message(clipboard ? core::trf("The clipboard holds more than {} MiB", mib)
                                   : core::trf("The drop is larger than {} MiB", mib),
                         true);
            return;
        }
        case fs::SaveProblem::too_slow:
            show_message(
                clipboard ? core::tr("The program offering the clipboard did not send it in time")
                          : core::tr("The program dropping it did not send it in time"),
                true);
            return;
        case fs::SaveProblem::not_a_picture:
            show_message(clipboard
                             ? core::tr("The clipboard image is in a format Nordend does not know")
                             : core::tr("The dropped image is in a format Nordend does not know"),
                         true);
            return;
        case fs::SaveProblem::not_mounted:
        case fs::SaveProblem::refused:
            show_message(saved.why, true);
            return;
        case fs::SaveProblem::failed: {
            const std::string name =
                folder.has_filename() ? folder.filename().string() : folder.string();
            show_message(
                clipboard
                    ? core::trf("Cannot save the clipboard in {}: {}", name, saved.error.message())
                    : core::trf("Cannot save the drop in {}: {}", name, saved.error.message()),
                true);
            return;
        }
    }
}

void Browser::scroll_near_edge() {
    // Only after a scroll of the same list: whatever else changes, the mark stays.
    const std::optional<ListOffset> before = std::exchange(auto_scroll_at_, list_offset());
    if (before && auto_scroll_at_ && before->folder == auto_scroll_at_->folder &&
        before->offset != auto_scroll_at_->offset) {
        move_drag();
    }
    if (auto_scroll_ == 0.0F) {
        stop_auto_scroll();
        return;
    }
    const ui::PointerEvent scroll{
        .kind = ui::PointerEvent::Kind::scroll,
        .x = drop_x_,
        .y = drop_y_,
        .wheel_y = auto_scroll_,
    };
    Tab& tab = tabs_.at(active_);
    if (tab.secondary) {
        if (right_pane_area_.contains(drop_x_, drop_y_)) {
            pane_pointer(*tab.secondary, scroll, Clock::now());
        } else if (left_pane_area_.contains(drop_x_, drop_y_)) {
            pane_pointer(*tab.primary, scroll, Clock::now());
        } else {
            stop_auto_scroll();
            return;
        }
    } else {
        view_pointer(scroll, Clock::now());
    }
    redraw_();
}

void Browser::stop_auto_scroll() {
    auto_scroll_at_.reset();
    auto_scroll_ = 0.0F;
    loop_.remove(auto_scroll_timer_);
    auto_scroll_timer_ = 0;
}

void Browser::drop_paths(const std::filesystem::path& folder,
                         std::vector<std::filesystem::path> paths,
                         const std::filesystem::path& base, bool move) {
    if (fs::is_trash(folder)) {
        trash_paths(paths, Purpose::user, base);
        return;
    }
    if (const std::string why = refusal(folder, paths); !why.empty()) {
        show_message(why, false);
        return;
    }
    if (base.empty()) {
        transfer_paths(folder, paths, move, std::nullopt);
        return;
    }
    const ui::Modifiers modifiers = dnd_.modifiers ? dnd_.modifiers() : ui::Modifiers{};
    if (modifiers.alt) {
        drop_menu(folder, std::move(paths), base);
        return;
    }
    if (modifiers.ctrl || modifiers.shift) {
        transfer_paths(folder, paths, modifiers.shift && !modifiers.ctrl, std::nullopt, false,
                       base);
        return;
    }
    // On the same disk it moves, onto another (or a phone) it copies: a stat, on a worker.
    ++operations_;
    std::filesystem::path from = paths.front().parent_path();  // before paths moves away
    pool_.submit(
        core::Priority::visible,
        [folder, from = std::move(from),
         mountinfo = place_sources_.mountinfo](const core::CancelToken& /*token*/) {
            struct stat to_stat{};
            struct stat from_stat{};
            if (::stat(folder.c_str(), &to_stat) != 0 || ::stat(from.c_str(), &from_stat) != 0 ||
                to_stat.st_dev != from_stat.st_dev) {
                return false;
            }
            return !fs::takes_copies_only(
                fs::mount_type_of(fs::read_proc_file(mountinfo), to_stat.st_dev));
        },
        [this, alive = alive_, folder, base, paths = std::move(paths)](bool same_disk) {
            if (!*alive) {
                return;
            }
            --operations_;
            transfer_paths(folder, paths, same_disk, std::nullopt, false, base);
        });
}

void Browser::drop_menu(const std::filesystem::path& folder,
                        std::vector<std::filesystem::path> paths,
                        const std::filesystem::path& base) {
    ++menu_generation_;
    menu_loaders_.clear();
    // Each item keeps its own copy of the paths: the drag is gone once the menu shows.
    MenuItem move;
    move.id = "move_here";
    move.label = core::tr("Move Here");
    move.action = [this, folder, base, paths] {
        transfer_paths(folder, paths, true, std::nullopt, false, base);
    };
    MenuItem copy;
    copy.id = "copy_here";
    copy.label = core::tr("Copy Here");
    copy.action = [this, folder, base, paths] {
        transfer_paths(folder, paths, false, std::nullopt, false, base);
    };
    MenuItem link;
    link.id = "link_here";
    link.label = core::tr("Link Here");
    link.action = [this, folder, paths = std::move(paths)] { link_paths(folder, paths); };
    std::vector<MenuItem> items;
    items.push_back(std::move(move));
    items.push_back(std::move(copy));
    items.push_back(std::move(link));
    menu_.open(drop_x_, drop_y_, std::move(items), false);
}

void Browser::add_to_sidebar(std::vector<std::filesystem::path> folders) {
    std::erase_if(folders, [](const std::filesystem::path& path) {
        return fs::is_trash(path) || fs::is_search(path);
    });
    // The root of a share listed here keeps the address it was opened with.
    bool queued = false;
    std::erase_if(folders, [&](const std::filesystem::path& path) {
        const auto share = std::ranges::find_if(places_, [&path](const fs::Place& place) {
            return place.section == fs::Place::Section::network && place.network.mounted &&
                   place.path == path;
        });
        if (share == places_.end() || share->network.bookmarked) {
            return share != places_.end();
        }
        add_network_to_sidebar(share->network.uri);
        queued = true;
        return true;
    });
    if (folders.empty() && queued) {
        return;
    }
    if (folders.empty()) {
        show_message(core::tr("Already in the sidebar"), false);
        return;
    }
    BookmarkChange change;
    change.add = std::move(folders);
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::remove_from_sidebar(const std::filesystem::path& folder) {
    BookmarkChange change;
    change.remove = folder;
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::rename_bookmark(const std::filesystem::path& folder, std::string label) {
    BookmarkChange change;
    change.rename = std::pair{folder, std::move(label)};
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::repoint_bookmark(const std::filesystem::path& from, std::filesystem::path to) {
    BookmarkChange change;
    change.repoint = std::pair{from, std::move(to)};
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::move_bookmark(const std::filesystem::path& folder, int step) {
    BookmarkChange change;
    change.move = std::pair{folder, step};
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::add_network_to_sidebar(const std::string& uri) {
    BookmarkChange change;
    change.add_network = uri;
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::remove_network_from_sidebar(const std::string& uri) {
    BookmarkChange change;
    change.remove_network = uri;
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::rename_network_bookmark(const std::string& uri, std::string label) {
    BookmarkChange change;
    change.rename_network = std::pair{uri, std::move(label)};
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::move_network_bookmark(const std::string& uri, int step) {
    BookmarkChange change;
    change.move_network = std::pair{uri, step};
    bookmark_changes_.push_back(std::move(change));
    next_bookmark_change();
}

void Browser::next_bookmark_change() {
    if (bookmark_busy_ || bookmark_changes_.empty()) {
        return;
    }
    BookmarkChange change = std::move(bookmark_changes_.front());
    bookmark_changes_.pop_front();
    bookmark_busy_ = true;
    ++operations_;

    // What the change did, for the message.
    struct Outcome {
        std::vector<std::string> added;
        std::size_t present{0};
        std::size_t not_folders{0};
        std::string removed;
        std::string error;
        std::string edited;  // what a rename or a new folder did, for the message
        bool changed{false};
        std::optional<std::filesystem::path> follow;  // where the sidebar's cursor goes now
    };

    pool_.submit(
        core::Priority::visible,
        [file = bookmarks_file_.value_or(fs::bookmarks_file(place_sources_)),
         mountinfo = place_sources_.mountinfo,
         change = std::move(change)](const core::CancelToken& /*token*/) {
            Outcome outcome;
            core::TextFile read = core::read_text_file(file);
            if (!read.error.empty()) {
                outcome.error = read.error;
                return outcome;
            }
            std::string text = std::move(read.text);
            bool changed = false;
            const auto add_address = [&](const std::string& address) {
                if (std::optional<std::string> more = fs::add_network_bookmark(text, address)) {
                    text = std::move(*more);
                    changed = true;
                    outcome.added.push_back(fs::parse_network_bookmarks(address).front().label);
                } else {
                    ++outcome.present;
                }
            };
            if (change.add_network) {
                add_address(*change.add_network);
            }
            const std::string mounts =
                change.add.empty() ? std::string{} : fs::read_proc_file(mountinfo);
            for (const std::filesystem::path& folder : change.add) {
                std::error_code ignored;
                if (const std::optional<std::string> address =
                        fs::network_address_of(mounts, folder)) {
                    add_address(*address);  // its path is gone once the share is disconnected
                } else if (!std::filesystem::is_directory(folder, ignored)) {
                    ++outcome.not_folders;
                } else if (std::optional<std::string> more = fs::add_bookmark(text, folder)) {
                    text = std::move(*more);
                    changed = true;
                    std::filesystem::path normal = folder.lexically_normal();
                    if (!normal.has_filename()) {
                        normal = normal.parent_path();  // a trailing slash
                    }
                    outcome.added.push_back(normal.filename().string());
                } else {
                    ++outcome.present;
                }
            }
            if (change.remove) {
                if (std::optional<std::string> less = fs::remove_bookmark(text, *change.remove)) {
                    text = std::move(*less);
                    changed = true;
                    outcome.removed = change.remove->filename().string();
                }
            }
            if (change.rename) {
                const auto& [folder, label] = *change.rename;
                if (std::optional<std::string> renamed = fs::rename_bookmark(text, folder, label);
                    renamed && *renamed != text) {
                    text = std::move(*renamed);
                    changed = true;
                    const std::string shown = label.empty() ? folder.filename().string() : label;
                    outcome.edited = core::trf("Renamed “{}” in the sidebar", shown);
                }
            }
            if (change.repoint) {
                const auto& [from, to] = *change.repoint;
                std::error_code ignored;
                const std::vector<fs::Place> bookmarks = fs::parse_bookmarks(text);
                const bool there = std::ranges::any_of(bookmarks, [&](const fs::Place& place) {
                    return place.path.lexically_normal() == to.lexically_normal();
                });
                if (!std::filesystem::is_directory(to, ignored)) {
                    ++outcome.not_folders;
                } else if (there) {
                    ++outcome.present;
                } else if (std::optional<std::string> moved =
                               fs::repoint_bookmark(text, from, to)) {
                    text = std::move(*moved);
                    changed = true;
                    outcome.edited = core::trf("The bookmark now opens “{}”",
                                               to.lexically_normal().filename().string());
                    outcome.follow = to.lexically_normal();
                }
            }
            if (change.move) {
                const auto& [folder, step] = *change.move;
                if (std::optional<std::string> moved = fs::move_bookmark(text, folder, step)) {
                    text = std::move(*moved);
                    changed = true;  // the sidebar shows it: no message
                }
            }
            if (change.remove_network) {
                const std::vector<fs::Place> before = fs::parse_network_bookmarks(text);
                std::string removed_label = *change.remove_network;
                for (const fs::Place& p : before) {
                    if (p.network.uri == *change.remove_network) {
                        removed_label = p.label;
                        break;
                    }
                }
                if (std::optional<std::string> less =
                        fs::remove_network_bookmark(text, *change.remove_network)) {
                    text = std::move(*less);
                    changed = true;
                    outcome.removed = std::move(removed_label);
                }
            }
            if (change.rename_network) {
                const auto& [uri, label] = *change.rename_network;
                if (std::optional<std::string> renamed =
                        fs::rename_network_bookmark(text, uri, label);
                    renamed && *renamed != text) {
                    text = std::move(*renamed);
                    changed = true;
                    std::string shown = label;
                    if (shown.empty()) {
                        for (const fs::Place& p : fs::parse_network_bookmarks(text)) {
                            if (p.network.uri == uri) {
                                shown = p.label;
                                break;
                            }
                        }
                    }
                    outcome.edited = core::trf("Renamed “{}” in the sidebar", shown);
                }
            }
            if (change.move_network) {
                const auto& [uri, step] = *change.move_network;
                if (std::optional<std::string> moved = fs::move_network_bookmark(text, uri, step)) {
                    text = std::move(*moved);
                    changed = true;
                }
            }
            outcome.changed = changed;
            if (changed) {
                if (const std::error_code error = core::write_file_atomically(file, text)) {
                    outcome.error = error.message();
                    outcome.added.clear();
                    outcome.removed.clear();
                }
            }
            return outcome;
        },
        [this, alive = alive_](const Outcome& outcome) {
            if (!*alive) {
                return;
            }
            --operations_;
            bookmark_busy_ = false;
            if (!outcome.error.empty()) {
                show_message(core::trf("The sidebar could not be changed: {}", outcome.error),
                             true);
            } else if (outcome.added.size() == 1) {
                show_message(core::trf("“{}” added to the sidebar", outcome.added.front()), false);
            } else if (!outcome.added.empty()) {
                show_message(
                    core::trnf("{} folders added to the sidebar", "{} folders added to the sidebar",
                               outcome.added.size(), outcome.added.size()),
                    false);
            } else if (!outcome.removed.empty()) {
                show_message(core::trf("“{}” removed from the sidebar", outcome.removed), false);
            } else if (!outcome.edited.empty()) {
                show_message(outcome.edited, false);
            } else if (outcome.present > 0) {
                show_message(core::tr("Already in the sidebar"), false);
            } else if (outcome.not_folders > 0) {
                show_message(core::tr("Only folders go in the sidebar"), false);
            }
            if (outcome.changed && outcome.error.empty() && places_reload_) {
                if (outcome.follow) {
                    sidebar_follow_ = *outcome.follow;
                    sidebar_follow_moves_ = sidebar_.cursor_moves();
                }
                places_reload_();
            }
            next_bookmark_change();
        });
}

void Browser::open_place(const fs::Place& place) {
    if (place.is_gvfs_device()) {
        if (place.network.needs_rules) {
            show_message(core::trf("Cannot open “{}”: install gvfs-mtp (or gvfs-backends on Debian "
                                   "and Ubuntu)",
                                   place.label),
                         true);
            return;
        }
        if (place.network.connecting || connecting_.contains(place.network.uri)) {
            return;
        }
        if (place.network.mounted && !place.path.empty()) {
            open(place.path);
            return;
        }
        connect_network_place(place, true, false);
        return;
    }
    if (place.section == fs::Place::Section::network) {
        if (place.network.connecting || connecting_.contains(place.network.uri)) {
            return;
        }
        if (place.network.mounted && !place.path.empty()) {
            open(place.path);
            return;
        }
        connect_network_place(place, true, false);
        return;
    }
    if (!place.disk.mounted) {
        mount_place(place, true);
        return;
    }
    open(place.path);
}

std::string Browser::network_error_message(const NetworkShares::Error& error,
                                           const std::string& label, const std::string& scheme) {
    const bool is_mtp = scheme == "mtp";
    const bool is_camera = scheme == "gphoto2";
    const bool is_device = is_mtp || is_camera;
    switch (error.kind) {
        case NetworkShares::ErrorKind::none:
            return {};
        case NetworkShares::ErrorKind::no_gvfs:
            if (is_mtp) {
                return core::tr(
                    "gvfs is not available: install gvfs and gvfs-mtp (or "
                    "gvfs-backends on Debian and Ubuntu)");
            }
            if (is_camera) {
                return core::tr(
                    "gvfs is not available: install gvfs and gvfs-gphoto2 (or "
                    "gvfs-backends on Debian and Ubuntu)");
            }
            return core::tr(
                "gvfs is not available: install the gvfs package to connect to network shares");
        case NetworkShares::ErrorKind::no_fuse:
            if (is_device) {
                return core::tr(
                    "gvfs-fuse is not available: install gvfs-fuse to open phones and "
                    "cameras as folders");
            }
            return core::tr(
                "gvfs-fuse is not available: install gvfs-fuse to open network shares as folders");
        case NetworkShares::ErrorKind::no_backend: {
            if (is_mtp) {
                return core::trf(
                    "Cannot open “{}”: install gvfs-mtp (or gvfs-backends on Debian "
                    "and Ubuntu)",
                    label);
            }
            if (is_camera) {
                return core::trf(
                    "Cannot open “{}”: install gvfs-gphoto2 (or gvfs-backends on "
                    "Debian and Ubuntu)",
                    label);
            }
            if (scheme == "smb") {
                return core::trf(
                    "Cannot connect to “{}”: install gvfs-smb (or gvfs-backends) for smb shares",
                    label);
            }
            return core::trf("Cannot connect to “{}”: install gvfs-backends for {} shares", label,
                             scheme.empty() ? std::string{"network"} : scheme);
        }
        case NetworkShares::ErrorKind::timeout:
            if (is_device) {
                return core::trf("“{}” did not respond: unlock it and check the USB cable", label);
            }
            return core::trf("“{}” did not respond: check the address and network connection",
                             label);
        case NetworkShares::ErrorKind::auth_failed:
            return core::trf("Sign-in to “{}” was rejected: check your username and password",
                             label);
        case NetworkShares::ErrorKind::cancelled:
            return core::trf("Connection to “{}” cancelled", label);
        case NetworkShares::ErrorKind::invalid_uri:
            return error.message.empty()
                       ? core::trf("“{}” has an invalid network address", label)
                       : core::trf("Cannot connect to “{}”: {}", label, error.message);
        case NetworkShares::ErrorKind::busy:
            if (is_mtp) {
                return core::tr(
                    "The phone is in use by another program: close it or unmount the "
                    "phone there first");
            }
            if (is_camera) {
                return core::tr(
                    "The camera is in use by another program: close it or unmount the "
                    "camera there first");
            }
            return core::trf("“{}” is in use: close the files open from it", label);
        case NetworkShares::ErrorKind::other:
            return error.message.empty()
                       ? core::trf("Could not connect to “{}”", label)
                       : core::trf("Could not connect to “{}”: {}", label, error.message);
    }
    return {};
}

void Browser::AuthPrompt::abort() {
    if (const auto answer = std::exchange(password, nullptr)) {
        answer({}, true);
    }
    if (const auto answer = std::exchange(choice, nullptr)) {
        answer(0, true);
    }
}

void Browser::ask_auth(AuthPrompt prompt) {
    if (auth_.seq != 0 && auth_.seq != prompt.seq) {
        auth_waiting_.push_back(std::move(prompt));
        return;
    }
    auth_.abort();
    auth_ = std::move(prompt);
    auth_.show();
}

void Browser::end_auth(std::uint64_t seq) {
    // Taken out first: an answer may come back here.
    std::vector<AuthPrompt> ended;
    for (auto it = auth_waiting_.begin(); it != auth_waiting_.end();) {
        if (it->seq == seq) {
            ended.push_back(std::move(*it));
            it = auth_waiting_.erase(it);
        } else {
            ++it;
        }
    }
    const bool had_card = auth_.seq == seq;
    if (had_card) {
        ended.push_back(std::exchange(auth_, {}));
        network_auth_.close();
    }
    for (AuthPrompt& prompt : ended) {
        prompt.abort();
    }
    if (had_card && auth_.seq == 0 && !auth_waiting_.empty()) {
        AuthPrompt next = std::move(auth_waiting_.front());
        auth_waiting_.pop_front();
        ask_auth(std::move(next));
    }
}

bool Browser::open_address(std::string_view address) {
    const std::optional<fs::Place> typed = fs::network_place(address);
    if (!typed) {
        show_message(core::tr("Write an address as smb://server/share, sftp://user@server/folder "
                              "or nextcloud://user@server"),
                     true);
        return false;
    }
    const auto listed = [&] {
        return std::ranges::find_if(places_, [&typed](const fs::Place& place) {
            return place.section == fs::Place::Section::network &&
                   fs::same_network_address(place.network.uri, typed->network.uri);
        });
    };
    if (listed() == places_.end()) {
        typed_shares_.push_back(*typed);
        if (network_.refresh) {
            network_.refresh();
        }
        if (listed() == places_.end()) {
            set_places(with_typed_shares(places_));
        }
    }
    open_place(fs::Place{*listed()});
    return true;
}

std::vector<fs::Place> Browser::with_typed_shares(std::vector<fs::Place> places) const {
    for (const fs::Place& typed : typed_shares_) {
        if (std::ranges::any_of(places, [&typed](const fs::Place& place) {
                return fs::same_network_address(place.network.uri, typed.network.uri);
            })) {
            continue;
        }
        places.insert(std::ranges::find(places, fs::Place::Section::drives, &fs::Place::section),
                      typed);
    }
    return places;
}

void Browser::forget_typed_share(const std::string& uri) {
    std::erase_if(typed_shares_,
                  [&uri](const fs::Place& typed) { return typed.network.uri == uri; });
    std::erase_if(places_, [&uri](const fs::Place& place) {
        return place.section == fs::Place::Section::network && !place.network.bookmarked &&
               place.network.uri == uri;
    });
}

void Browser::connect_network_place(const fs::Place& place, bool open_after, bool new_tab) {
    if (!network_.mount || place.network.uri.empty()) {
        return;
    }
    const std::string uri = place.network.uri;
    if (connecting_.contains(uri)) {
        return;  // One connection per share across all tabs.
    }
    const std::uint64_t seq = ++network_connect_seq_;
    const std::string server = place.network.host.empty() ? place.label : place.network.host;
    connecting_.emplace(uri, ActiveNetworkConnect{.seq = seq,
                                                  .mount_id = 0,
                                                  .label = place.label,
                                                  .server = server,
                                                  .scheme = place.network.scheme,
                                                  .open_after = open_after,
                                                  .new_tab = new_tab,
                                                  .prompted_password = false});
    show_places();

    NetworkShares::MountCallbacks callbacks;
    callbacks.on_password = [this, alive = alive_, uri, seq](
                                const NetworkAuthCard::PasswordRequest& prompt,
                                NetworkShares::AnswerPassword answer) {
        if (!*alive) {
            if (answer) {
                answer({}, true);
            }
            return;
        }
        const auto it = connecting_.find(uri);
        if (it == connecting_.end() || it->second.seq != seq) {
            if (answer) {
                answer({}, true);
            }
            return;
        }
        NetworkAuthCard::PasswordRequest req = prompt;
        req.server = it->second.server;
        req.unencrypted = it->second.scheme == "ftp" || it->second.scheme == "dav";
        req.retry = it->second.prompted_password && req.message == it->second.last_password_prompt;
        it->second.prompted_password = true;
        it->second.last_password_prompt = req.message;

        ask_auth({.uri = uri,
                  .seq = seq,
                  .show = [this, req = std::move(req)] { network_auth_.open_password(req); },
                  .password = std::move(answer),
                  .choice = nullptr});
    };
    callbacks.on_question = [this, alive = alive_, uri, seq](
                                const NetworkAuthCard::QuestionRequest& prompt,
                                NetworkShares::AnswerChoice answer) {
        if (!*alive) {
            if (answer) {
                answer(0, true);
            }
            return;
        }
        const auto it = connecting_.find(uri);
        if (it == connecting_.end() || it->second.seq != seq) {
            if (answer) {
                answer(0, true);
            }
            return;
        }
        NetworkAuthCard::QuestionRequest req = prompt;
        req.server = it->second.server;

        ask_auth({.uri = uri,
                  .seq = seq,
                  .show = [this, req = std::move(req)] { network_auth_.open_question(req); },
                  .password = nullptr,
                  .choice = std::move(answer)});
    };

    const NetworkShares::MountId mount_id = network_.mount(
        uri, std::move(callbacks),
        [this, alive = alive_, uri, seq](const std::filesystem::path& folder,
                                         const NetworkShares::Error& error) {
            if (!*alive) {
                return;
            }
            const auto it = connecting_.find(uri);
            if (it == connecting_.end() || it->second.seq != seq) {
                return;  // Already cancelled.
            }
            const ActiveNetworkConnect finished = std::move(it->second);
            connecting_.erase(it);
            end_auth(seq);
            if (error.kind != NetworkShares::ErrorKind::none) {
                forget_typed_share(uri);
            }
            show_places();

            if (error.kind != NetworkShares::ErrorKind::none) {
                const bool is_error = error.kind != NetworkShares::ErrorKind::cancelled;
                show_message(network_error_message(error, finished.label, finished.scheme),
                             is_error);
                return;
            }
            if (finished.open_after && !folder.empty()) {
                if (finished.new_tab && !pick_) {
                    open_tab(folder, true);
                } else {
                    open(folder);
                }
            }
        });
    if (const auto it = connecting_.find(uri); it != connecting_.end() && it->second.seq == seq) {
        if (mount_id == 0) {
            connecting_.erase(it);
            end_auth(seq);
            show_places();
        } else {
            it->second.mount_id = mount_id;
        }
    }
}

void Browser::cancel_network_connect(const std::string& uri) {
    const auto it = connecting_.find(uri);
    if (it == connecting_.end()) {
        return;
    }
    const ActiveNetworkConnect active = std::move(it->second);
    connecting_.erase(it);
    forget_typed_share(uri);
    end_auth(active.seq);
    if (network_.cancel_mount && active.mount_id != 0) {
        network_.cancel_mount(active.mount_id);
    }
    if (*alive_) {
        show_places();
        show_message(core::trf("Connection to “{}” cancelled", active.label), false);
    }
}

void Browser::cancel_all_network_connects() {
    if (connecting_.empty()) {
        return;
    }
    const std::map<std::string, ActiveNetworkConnect> pending = std::exchange(connecting_, {});
    std::deque<AuthPrompt> prompts = std::exchange(auth_waiting_, {});
    prompts.push_back(std::exchange(auth_, {}));
    network_auth_.close();
    for (AuthPrompt& prompt : prompts) {
        prompt.abort();
    }
    if (network_.cancel_mount) {
        for (const auto& [uri, active] : pending) {
            if (active.mount_id != 0) {
                network_.cancel_mount(active.mount_id);
            }
        }
    }
    if (*alive_) {
        show_places();
    }
}

void Browser::unmount_network_place(const fs::Place& place) {
    if (!network_.unmount || !place.network.mounted || place.network.dbus_id.empty() ||
        place.network.object_path.empty()) {
        return;
    }
    if (disk_busy(place, false)) {
        show_message(
            place.is_gvfs_device()
                ? core::trf("“{}” cannot be unmounted while a file operation is using it",
                            place.label)
                : core::trf("“{}” cannot be disconnected while a file operation is using it",
                            place.label),
            true);
        return;
    }
    const std::filesystem::path mp =
        place.network.mount_point.empty() ? place.path : place.network.mount_point;
    if (!mp.empty()) {
        unmounting_network_.insert(mp.string());
    }
    for (const std::filesystem::path& mount : disk_mounts(place, false)) {
        leave_disk(mount);
    }
    info_pane_.forget_summary();
    ++operations_;
    ask_network_unmount(place, mp.string(), true);
}

void Browser::ask_network_unmount(const fs::Place& place, const std::string& mp_key, bool retry) {
    network_.unmount(
        place.network.dbus_id, place.network.object_path,
        [this, alive = alive_, place, name = place.label, mp_key,
         retry](const NetworkShares::Error& error) {
            if (!*alive) {
                return;
            }
            if (retry && error.kind == NetworkShares::ErrorKind::busy) {
                // The reads just cancelled may still hold their files for a moment.
                loop_.add_timer(kUnmountRetry, std::chrono::milliseconds{0},
                                [this, alive, place, mp_key] {
                                    if (*alive) {
                                        ask_network_unmount(place, mp_key, false);
                                    }
                                });
                return;
            }
            --operations_;
            if (error.kind != NetworkShares::ErrorKind::none) {
                unmounting_network_.erase(mp_key);
                if (error.kind == NetworkShares::ErrorKind::busy) {
                    show_message(core::trf("“{}” is in use: close the files open from it", name),
                                 true);
                } else {
                    show_message(
                        error.message.empty()
                            ? core::trf("“{}” could not be disconnected", name)
                            : core::trf("“{}” could not be disconnected: {}", name, error.message),
                        true);
                }
                return;
            }
            const bool still_mounted =
                network_.mounted_shares
                    ? std::ranges::any_of(network_.mounted_shares(),
                                          [&mp_key](const NetworkShares::MountedShare& share) {
                                              return share.mount_point.string() == mp_key;
                                          })
                    : std::ranges::any_of(places_, [&mp_key](const fs::Place& p) {
                          return (p.section == fs::Place::Section::network || p.is_gvfs_device()) &&
                                 p.network.mounted && p.network.mount_point.string() == mp_key;
                      });
            if (!still_mounted) {
                unmounting_network_.erase(mp_key);
            }
            show_message(core::trf("“{}” disconnected", name), false);
        });
}

void Browser::sync_network_mounts() {
    if (!network_.mounted_shares) {
        return;
    }
    std::map<std::filesystem::path, MountedShareInfo> next;
    for (const NetworkShares::MountedShare& share : network_.mounted_shares()) {
        if (share.mount_point.empty()) {
            continue;
        }
        std::string label;
        bool is_device = share.is_device;
        for (const fs::Place& place : places_) {
            if ((place.section == fs::Place::Section::network || place.is_gvfs_device()) &&
                place.network.mount_point == share.mount_point) {
                is_device = is_device || place.is_gvfs_device();
                if (!place.label.empty()) {
                    label = place.label;
                    break;
                }
            }
        }
        if (label.empty()) {
            if (const auto prev = mounted_network_shares_.find(share.mount_point);
                prev != mounted_network_shares_.end()) {
                is_device = is_device || prev->second.is_device;
                if (!prev->second.label.empty()) {
                    label = prev->second.label;
                }
            }
            if (label.empty()) {
                label = !share.label.empty() ? share.label : share.mount_point.filename().string();
            }
        }
        next.emplace(share.mount_point,
                     MountedShareInfo{.label = std::move(label), .is_device = is_device});
    }
    for (const auto& [mp, info] : next) {
        if (!mounted_network_shares_.contains(mp)) {
            unmounting_network_.erase(mp.string());
        }
    }

    struct Disappeared {
        std::filesystem::path mount_point;
        MountedShareInfo info;
    };

    std::vector<Disappeared> disappeared;
    for (const auto& [mp, info] : mounted_network_shares_) {
        if (!next.contains(mp)) {
            const bool ours = unmounting_network_.erase(mp.string()) > 0;
            if (!ours) {
                disappeared.push_back({.mount_point = mp, .info = info});
            }
        }
    }
    mounted_network_shares_ = std::move(next);
    const std::shared_ptr<bool> alive = alive_;
    for (const Disappeared& gone : disappeared) {
        if (gone.info.is_device) {
            leave_unplugged_device(gone.mount_point);
            if (!*alive) {
                return;
            }
            show_message(core::trf("“{}” was disconnected", gone.info.label), true);
        } else {
            mark_share_disconnected(gone.mount_point, gone.info.label);
        }
    }
}

void Browser::mark_share_disconnected(const std::filesystem::path& mount_point,
                                      const std::string& label) {
    sidebar_.release_under(mount_point);
    if (mount_point.empty()) {
        return;
    }
    pull_drag_back();
    const std::filesystem::path normal_mp = normalize_dir(mount_point);
    const std::string message = core::trf("“{}” was disconnected", label);
    const auto disconnect_if_inside = [&](Folder* folder) {
        if (folder != nullptr && !folder->model().error() &&
            path_inside_mount(folder->base(), normal_mp)) {
            folder->mark_disconnected(message);
        }
    };
    for_each_pane([&](Pane& p) {
        for (std::size_t i = 0; i < p.columns.column_count(); ++i) {
            disconnect_if_inside(&p.columns.column(i).folder());
        }
        disconnect_if_inside(p.grid.folder().get());
        disconnect_if_inside(p.details.folder().get());
    });
}

bool Browser::pane_on_mount(const Pane& target, const std::filesystem::path& normal_mp) {
    if (const std::shared_ptr<Folder> shown = folder_of(target);
        shown && path_inside_mount(shown->base(), normal_mp)) {
        return true;
    }
    for (std::size_t c = 0; c < target.columns.column_count(); ++c) {
        if (path_inside_mount(target.columns.column(c).folder().base(), normal_mp)) {
            return true;
        }
    }
    return false;
}

void Browser::leave_unplugged_device(const std::filesystem::path& mount_point) {
    sidebar_.release_under(mount_point);
    if (mount_point.empty()) {
        return;
    }
    const std::filesystem::path normal_mp = normalize_dir(mount_point);
    if (normal_mp.empty()) {
        return;
    }
    pull_drag_back();
    const bool any_on_mount = std::ranges::any_of(tabs_, [&](const Tab& tab) {
        return pane_on_mount(*tab.primary, normal_mp) ||
               (tab.secondary && pane_on_mount(*tab.secondary, normal_mp));
    });
    if (!any_on_mount) {
        return;
    }
    if (editor_.active() && editor_.folder() &&
        path_inside_mount(editor_.folder()->base(), normal_mp)) {
        editor_.cancel();
    }
    if (found_after_ && path_inside_mount(found_after_->folder, normal_mp)) {
        found_after_.reset();
    }
    if (drag_ && path_inside_mount(drag_->directory, normal_mp)) {
        drag_.reset();
        if (dnd_.cancel) {
            dnd_.cancel();
        }
    }
    const std::shared_ptr<bool> alive = alive_;
    if (pane_on_mount(pane(), normal_mp)) {
        quick_look_.close();
        if (menu_.is_open()) {
            menu_.close();
        }
        if (palette_.is_open()) {
            palette_.close();
        }
        if (rename_panel_.is_open()) {
            rename_panel_.close();
        }
        if (disk_usage_panel_.is_open()) {
            disk_usage_panel_.close();
        }
        if (confirm_.is_open()) {
            confirm_.close();
        }
        if (!*alive) {
            return;
        }
        path_entry_.close();
        stop_typing();
    }

    // First close any single split pane showing the unplugged phone when its sibling shows
    // something else.
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (!tabs_[i].secondary) {
            continue;
        }
        const bool left_on = pane_on_mount(*tabs_[i].primary, normal_mp);
        const bool right_on = pane_on_mount(*tabs_[i].secondary, normal_mp);
        if (left_on != right_on) {
            close_split_pane(i, left_on);
        }
    }

    // Now every tab is either completely off the phone or completely on it (including split tabs
    // with both panes on the phone).
    std::size_t other_tabs = 0;
    for (const Tab& tab : tabs_) {
        if (!pane_on_mount(*tab.primary, normal_mp)) {
            ++other_tabs;
        }
    }
    if (other_tabs > 0) {
        for (std::size_t i = tabs_.size(); i-- > 0;) {
            if (pane_on_mount(*tabs_[i].primary, normal_mp)) {
                remove_tab(i, false);
            }
        }
        return;
    }

    // All tabs show the unplugged phone: keep one unsplit view and move it to the home directory.
    while (tabs_.size() > 1) {
        const std::size_t victim = (active_ + 1 < tabs_.size()) ? (tabs_.size() - 1) : 0;
        remove_tab(victim, false);
    }
    if (tabs_.front().secondary) {
        close_split_pane(0, false);
    }
    const std::filesystem::path home =
        place_sources_.home.empty() ? std::filesystem::path{"/"} : place_sources_.home;
    leave_pane();
    open(home);
    enter_pane();
}

void Browser::on_folder_settled(const std::shared_ptr<Folder>& folder) {
    if (pending_result_selection_) {
        const std::shared_ptr<Folder> target = pending_result_selection_->folder.lock();
        if (!target) {
            pending_result_selection_.reset();
        } else if (target == folder) {
            const PendingResultSelection pending =
                std::exchange(pending_result_selection_, std::nullopt).value();
            if (!folder->model().error()) {
                select_present(*folder, pending.names, pending.started);
            }
        }
    }
    if (folder->model().error()) {
        if (network_.probe_phone) {
            network_.probe_phone(folder->path(), {});
        }
        return;
    }
    if (!folder->is_phone_root() || !folder->entries().empty()) {
        return;
    }
    if (!network_.probe_phone) {
        folder->set_phone_confirmed(true);
        return;
    }
    const std::uint64_t load_gen = folder->load_generation();
    const bool probing = network_.probe_phone(
        folder->path(), [weak = std::weak_ptr<Folder>{folder}, load_gen](bool present) {
            if (const std::shared_ptr<Folder> locked = weak.lock();
                locked && locked->load_generation() == load_gen) {
                locked->set_phone_confirmed(present);
            }
        });
    if (!probing) {
        folder->set_phone_confirmed(true);
    }
}

void Browser::mount_place(const fs::Place& place, bool open) {
    if (!devices_.mount || place.disk.volume.empty()) {
        return;
    }
    if (place.disk.locked) {
        ask_passphrase(place, open);
        return;
    }
    if (place.disk.volume == place.disk.encrypted) {
        show_message(core::trf("“{}” is unlocked, but has no file system to open", place.label),
                     false);
        return;
    }
    mount_volume(place.disk.volume, place.label, open, {});
}

void Browser::mount_volume(const std::string& volume, const std::string& name, bool open,
                           const std::string& unlocked) {
    show_message(core::trf("Mounting “{}”…", name), false);
    ++operations_;
    devices_.mount(volume, [this, alive = alive_, volume, name, open, unlocked](
                               const std::filesystem::path& where, const std::string& error) {
        if (!*alive) {
            return;
        }
        --operations_;
        if (!error.empty()) {
            show_message(core::trf("“{}” could not be mounted: {}", name, core::tr(error.c_str())),
                         true);
            // After these it may be mounted all the same.
            if (!quit_confirm_.is_open() &&
                (error == "call timed out" || error == "already mounted")) {
                lock_settled(unlocked);
            } else if (!unlocked.empty()) {
                lock_again(unlocked, name);
            }
            return;
        }
        if (!unlocked.empty() && quit_confirm_.is_open() && devices_.unmount) {
            ++operations_;
            devices_.unmount(volume, [this, alive, unlocked, name](const std::string& /*error*/) {
                if (!*alive) {
                    return;
                }
                --operations_;
                lock_again(unlocked, name);  // says so when the volume is still in use
            });
            return;
        }
        if (open) {
            this->open(where);
        }
        lock_settled(unlocked);
        if (!*alive) {
            return;
        }
        // A disk mounted read-only says why: NTFS left unclean by Windows or by a pull.
        ++operations_;
        pool_.submit(
            core::Priority::visible,
            [where](const core::CancelToken& /*token*/) {
                struct statvfs info{};
                return ::statvfs(where.c_str(), &info) == 0 && (info.f_flag & ST_RDONLY) != 0;
            },
            [this, alive, name](bool read_only) {
                if (!*alive) {
                    return;
                }
                --operations_;
                show_message(read_only ? core::trf("“{}” is read-only: it was not closed properly "
                                                   "(Windows' chkdsk or ntfsfix -d fixes it)",
                                                   name)
                                       : core::trf("“{}” mounted", name),
                             read_only);
            });
    });
}

bool Browser::is_locked_disk(const std::string& volume) const {
    return std::ranges::any_of(places_, [&volume](const fs::Place& place) {
        return place.disk.locked && place.disk.volume == volume;
    });
}

void Browser::give_up_unlocking() {
    // Closing the card would send the rest of the passphrase to the view.
    const bool unlocked = std::ranges::any_of(
        places_, [this](const fs::Place& place) { return place.disk.encrypted == unlock_.volume; });
    passphrase_.give_up(unlocked ? core::tr("This disk is already unlocked")
                                 : core::tr("This disk is no longer connected"));
}

void Browser::keep_open() {
    if (quit_confirm_.is_open()) {
        pending_exit_ = nullptr;
        quit_confirm_.close();
    }
}

void Browser::lock_settled(const std::string& encrypted) {
    std::erase(lock_pending_, encrypted);
    sync_quit_confirm();
}

void Browser::ask_passphrase(const fs::Place& place, bool open) {
    if (!devices_.unlock) {
        return;
    }
    if (std::ranges::contains(lock_pending_, place.disk.volume)) {
        show_message(core::trf("“{}” is still being unlocked or locked", place.label), false);
        return;
    }
    unlock_ = {.volume = place.disk.volume, .name = place.label, .open = open};
    passphrase_.open(place.label);
}

void Browser::unlock_disk(std::string_view passphrase) {
    lock_pending_.push_back(unlock_.volume);
    ++operations_;
    devices_.unlock(
        unlock_.volume, passphrase,
        [this, alive = alive_, request = unlock_](const std::string& volume,
                                                  const std::string& error) {
            if (!*alive) {
                return;
            }
            --operations_;
            // False after Escape.
            const bool asked = passphrase_.is_open() && unlock_.volume == request.volume;
            if (error.empty()) {
                if (asked) {
                    passphrase_.close();
                    unlock_ = {};
                }
                if (!asked || quit_confirm_.is_open()) {
                    lock_again(request.volume, request.name);
                } else {
                    mount_volume(volume, request.name, request.open, request.volume);
                }
                return;
            }
            const bool unanswered = error == "call timed out" || error == "connection lost";
            if (unanswered) {
                keep_open();
            }
            lock_settled(request.volume);
            if (!*alive) {
                return;
            }
            if (!asked) {
                if (unanswered) {
                    show_message(core::trf("“{}” may be unlocked: udisks2 did not "
                                           "answer",
                                           request.name),
                                 true);
                }
                return;
            }
            if (error == "wrong passphrase") {
                passphrase_.fail(core::tr("Wrong passphrase"));
                return;
            }
            const std::string problem = core::tr(error.c_str());
            if (is_locked_disk(request.volume)) {
                passphrase_.fail(core::trf("Could not be unlocked: {}", problem));
                return;
            }
            give_up_unlocking();
        });
}

void Browser::lock_again(const std::string& encrypted, const std::string& name) {
    if (!devices_.lock) {
        lock_settled(encrypted);
        return;
    }
    ++operations_;
    devices_.lock(encrypted, [this, alive = alive_, encrypted, name](const std::string& error) {
        if (!*alive) {
            return;
        }
        --operations_;
        if (!error.empty()) {
            keep_open();
            show_message(core::trf("“{}” is still unlocked: {}", name, core::tr(error.c_str())),
                         true);
        }
        lock_settled(encrypted);
    });
}

void Browser::extract_here(const std::filesystem::path& archive) {
    extract_here(std::vector<std::filesystem::path>{archive});
}

void Browser::extract_here(std::vector<std::filesystem::path> archives) {
    if (archives.empty()) {
        return;
    }
    if (transfers_pending() == 0) {
        operation_started_ = std::chrono::steady_clock::now();
    }
    const std::uint64_t batch_id = open_batch(Purpose::user, FileOperation::Kind::copy);
    Batch& batch = batches_.at(batch_id);
    batch.pending = 1;  // held until the series stops or finishes its last archive
    batch.extract.emplace(
        ExtractSeries{.archives = std::move(archives), .started = Folder::PickClock::now()});
    extract_next(batch_id);
}

void Browser::extract_next(std::uint64_t batch_id) {
    const auto it = batches_.find(batch_id);
    if (it == batches_.end() || !it->second.extract) {
        return;
    }
    ExtractSeries& series = *it->second.extract;
    if (series.stopped || series.next >= series.archives.size()) {
        if (--it->second.pending == 0) {
            finish_batch(it);
        }
        return;
    }
    const std::filesystem::path archive = series.archives[series.next++];
    series.listing = true;
    series.list_cancel = core::CancelToken{};
    const core::CancelToken cancel = series.list_cancel;

    struct Found {
        std::vector<std::string> names;
        std::string problem;
        std::size_t left_out{0};
    };

    // Which entries are at the archive's top is the tree's to say: on a worker.
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [archive, mime = mime_, closing = closing_, cancel](const core::CancelToken& /*token*/) {
            Found found;
            const auto stop = [&closing, &cancel] {
                return closing.cancelled() || cancel.cancelled();
            };
            if (stop()) {
                return found;
            }
            const std::shared_ptr<const fs::ArchiveTree> tree =
                fs::archive_tree(archive, mime.get(), stop);
            if (stop()) {
                return found;
            }
            if (const std::vector<fs::Entry>* top = tree->folder(""); top != nullptr) {
                found.names.reserve(top->size());
                for (const fs::Entry& entry : *top) {
                    found.names.push_back(entry.name);
                }
            }
            found.problem =
                tree->failure() == archive::Failure::none ? std::string{} : tree->detail();
            found.left_out = tree->left_out();
            return found;
        },
        [this, alive = alive_, batch_id, archive](Found found) {
            if (!*alive) {
                return;
            }
            --operations_;
            const auto batch = batches_.find(batch_id);
            if (batch == batches_.end() || !batch->second.extract) {
                return;
            }
            ExtractSeries& current = *batch->second.extract;
            current.listing = false;
            if (current.stopped) {
                if (--batch->second.pending == 0) {
                    finish_batch(batch);
                }
                return;
            }
            auto& [names, problem, left_out] = found;
            if (names.empty()) {
                const bool unread = !problem.empty();
                const std::string name = archive.filename().string();
                if (!unread && left_out > 0) {
                    const std::string unsafe =
                        core::trnf("{} entry with unsafe names left out",
                                   "{} entries with unsafe names left out", left_out, left_out);
                    const std::string line =
                        name.empty() ? unsafe : std::format("{}: {}", name, unsafe);
                    current.any_error = true;
                    current.problems.push_back(line);
                    if (current.many()) {
                        current.deferred_recent.push_back(
                            {.title = core::trf("Extracting “{}”", name),
                             .status = line,
                             .error = true});
                        ++operations_done_.count;
                        operations_done_.problems = true;
                    }
                } else if (current.many()) {
                    current.any_error = current.any_error || unread;
                    current.deferred_recent.push_back(
                        {.title = core::trf("Extracting “{}”", name),
                         .status = unread ? core::trf("The archive cannot be read: {}",
                                                      core::tr(problem.c_str()))
                                          : std::string{core::tr("The archive is empty")},
                         .error = true});
                    current.problems.push_back(unread ? core::trf("“{}” could not be read: {}",
                                                                  name, core::tr(problem.c_str()))
                                                      : core::trf("“{}” is empty", name));
                    ++operations_done_.count;
                    operations_done_.problems = true;
                } else {
                    current.any_error = unread;
                    current.problems.push_back(
                        unread
                            ? core::trf("The archive cannot be read: {}", core::tr(problem.c_str()))
                            : std::string{core::tr("The archive is empty")});
                }
                batch->second.failed = true;
                extract_next(batch_id);
                return;
            }
            // One item: as it is; more: inside a folder named after the archive.
            std::string into;
            if (names.size() > 1) {
                into = archive.filename().string();
                for (const std::string_view ending : {".tar.gz", ".tgz", ".zip", ".tar", ".gz"}) {
                    if (into.size() > ending.size() && into.ends_with(ending)) {
                        into.resize(into.size() - ending.size());
                        break;
                    }
                }
            }
            current.submitted_any = true;
            current.current_transfer = submit({.kind = fs::TransferKind::copy,
                                               .source = archive,
                                               .names = std::move(names),
                                               .destination = archive.parent_path(),
                                               .force_copy = false,
                                               .extract_into = std::move(into),
                                               .from_archive = true,
                                               .whole_archive = true},
                                              batch_id);
            set_initial_transfer_detail(std::string{core::tr("Getting ready to extract…")});
            redraw_();
        });
    update_transfer_bar();
    sync_operations();
    sync_quit_confirm();
    redraw_();
}

void Browser::open_from_archive(const Folder& folder, std::vector<fs::Entry> files) {
    if (files.empty()) {
        return;
    }
    if (!open_) {
        show_message(core::tr("Nothing here opens files"), false);
        return;
    }
    std::vector<std::string> names;
    names.reserve(files.size());
    for (const fs::Entry& file : files) {
        names.push_back(file.name);
    }
    show_message(files.size() == 1
                     ? core::trf("Extracting “{}” to open it…", files.front().name)
                     : core::trnf("Extracting {} files to open them…",
                                  "Extracting {} files to open them…", files.size(), files.size()),
                 false);
    ++operations_;
    pool_.submit(
        core::Priority::visible,
        [source = folder.path(), names = std::move(names)](const core::CancelToken& token) {
            return fs::extract_to_open(source, names, token);
        },
        [this, alive = alive_, files = std::move(files)](const fs::ExtractedToOpen& extracted) {
            if (!*alive) {
                return;
            }
            --operations_;
            const fs::TransferResult& result = extracted.result;
            if (!result.refused.empty()) {
                show_message(result.refused, true);
                return;
            }
            std::unordered_map<std::string, const fs::PlacedItem*> extracted_by_name;
            extracted_by_name.reserve(result.items.size());
            for (const fs::PlacedItem& item : result.items) {
                extracted_by_name.try_emplace(item.from.filename().string(), &item);
            }
            std::vector<fs::Entry> opened;
            opened.reserve(files.size());
            for (const fs::Entry& file : files) {
                // By where it came from: a disk may have refused its name.
                if (const auto item = extracted_by_name.find(file.name);
                    item != extracted_by_name.end()) {
                    opened.push_back(file);
                    opened.back().name = item->second->to.filename().string();
                }
            }
            if (opened.empty()) {
                show_message(result.errors.empty()
                                 ? std::string{core::tr("Nothing could be extracted")}
                                 : result.errors.front(),
                             true);
                return;
            }
            if (!result.errors.empty()) {
                show_message(
                    core::trnf("{} could not be opened: {}", "{} could not be opened: {}",
                               result.errors.size(), result.errors.size(), result.errors.front()),
                    true);
            }
            open_(extracted.folder, std::move(opened));
        });
}

bool Browser::opens_as_folder(const fs::Entry& file) const {
    const fs::MimeId type =
        file.mime != fs::kUnknownMime ? file.mime : mime_->by_name(file.name).mime;
    const engines::Family* family = engines::installed()->find(*mime_, type);
    return family != nullptr && family->shows == engines::Shows::archive;
}

bool is_disc_image(std::string_view mime) {
    return mime == "application/vnd.efi.iso" || mime == "application/x-cd-image" ||
           mime == "application/x-iso9660-image";
}

void Browser::mount_image(const std::filesystem::path& image) {
    if (!devices_.mount_image) {
        return;
    }
    const std::string name = image.filename().string();
    show_message(core::trf("Mounting “{}”…", name), false);
    ++operations_;
    devices_.mount_image(image, [this, alive = alive_, name](const std::filesystem::path& where,
                                                             const std::string& error) {
        if (!*alive) {
            return;
        }
        --operations_;
        if (!error.empty()) {
            show_message(core::trf("“{}” could not be mounted: {}", name, core::tr(error.c_str())),
                         true);
            return;
        }
        open(where);
        show_message(core::trf("“{}” mounted, read-only", name), false);
    });
}

bool Browser::leave_disk(const std::filesystem::path& mount_point) {
    // A level still being read would hold the disk open.
    sidebar_.release_under(mount_point);
    if (mount_point.empty()) {
        return false;
    }
    const bool was_read = info_pane_.forget_sum_in(mount_point);
    pull_drag_back();
    const std::filesystem::path home =
        place_sources_.home.empty() ? std::filesystem::path{"/"} : place_sources_.home;
    const std::size_t saved_tab = active_;
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        active_ = i;
        Tab& tab = tabs_.at(i);
        const bool saved_secondary = tab.secondary_active;
        const auto check = [&](bool secondary) {
            tab.secondary_active = secondary;
            Pane& p = secondary ? *tab.secondary : *tab.primary;
            bool in_mount = false;
            if (const std::shared_ptr<Folder> shown = current_folder()) {
                const std::filesystem::path inside = shown->base().lexically_relative(mount_point);
                in_mount = !inside.empty() && *inside.begin() != "..";
            }
            for (std::size_t c = 0; !in_mount && c < p.columns.column_count(); ++c) {
                const std::filesystem::path inside =
                    p.columns.column(c).folder().base().lexically_relative(mount_point);
                in_mount = !inside.empty() && *inside.begin() != "..";
            }
            if (in_mount) {
                open(home);
            }
        };
        check(false);
        if (tab.secondary) {
            check(true);
        }
        tab.secondary_active = saved_secondary;
    }
    active_ = saved_tab;
    return was_read;
}

void Browser::ask_disk(const DiskRequest& request, const std::string& volume, bool again,
                       const Devices::Done& done) {
    request(volume, [this, alive = alive_, request, volume, again, done](const std::string& error) {
        if (!*alive) {
            return;
        }
        if (!again || error != "in use") {
            done(error);
            return;
        }
        loop_.add_timer(kUnmountRetry, std::chrono::milliseconds{0},
                        [this, alive, request, volume, done] {
                            if (*alive) {
                                ask_disk(request, volume, false, done);
                            }
                        });
    });
}

std::vector<std::filesystem::path> Browser::disk_mounts(const fs::Place& place,
                                                        bool whole_drive) const {
    std::vector<std::filesystem::path> mounts;
    const auto add_mount = [&mounts](const std::filesystem::path& path) {
        const std::filesystem::path normal = normalize_dir(path);
        if (!normal.empty() && std::ranges::find(mounts, normal) == mounts.end()) {
            mounts.push_back(normal);
        }
    };
    add_mount(place.path);
    if (place.section == fs::Place::Section::network || place.is_gvfs_device()) {
        add_mount(place.network.mount_point);
        return mounts;
    }
    const bool shared_drive = whole_drive && !place.disk.drive.empty() && place.disk.drive != "/";
    for (const fs::Place& other : places_) {
        if ((!place.disk.volume.empty() && other.disk.volume == place.disk.volume) ||
            (shared_drive && other.disk.drive == place.disk.drive) ||
            (!place.disk.encrypted.empty() && other.disk.encrypted == place.disk.encrypted)) {
            add_mount(other.path);
        }
    }
    return mounts;
}

bool Browser::disk_busy(const fs::Place& place, bool whole_drive) const {
    if (submitted_.empty() && pending_extract_archives() == 0 && pending_retry_series() == 0) {
        return false;
    }
    const std::vector<std::filesystem::path> mounts = disk_mounts(place, whole_drive);
    for (const Submitted& entry : submitted_) {
        for (const std::filesystem::path& path : entry.paths) {
            if (std::ranges::any_of(mounts, [&](const std::filesystem::path& mount) {
                    return path_inside_mount(path, mount);
                })) {
                return true;
            }
        }
        if (std::ranges::any_of(mounts, [&](const std::filesystem::path& mount) {
                return item_inside_mount(entry.item_source, entry.item_names, mount);
            })) {
            return true;
        }
    }
    for (const auto& [id, batch] : batches_) {
        if (batch.retry && !batch.retry->stopped) {
            const RetrySeries& series = *batch.retry;
            const auto uses_mount = [&](const fs::TransferRequest& request) {
                for (const std::filesystem::path& path : transfer_paths_of(request)) {
                    if (std::ranges::any_of(mounts, [&](const std::filesystem::path& mount) {
                            return path_inside_mount(path, mount);
                        })) {
                        return true;
                    }
                }
                const std::filesystem::path item_source = source_dir_of(request.source);
                return !item_source.empty() &&
                       std::ranges::any_of(mounts, [&](const std::filesystem::path& mount) {
                           return item_inside_mount(item_source, request.names, mount);
                       });
            };
            if (series.preparing && uses_mount(series.source->request)) {
                return true;
            }
            for (std::size_t i = series.next; i < series.requests.size(); ++i) {
                if (uses_mount(series.requests[i])) {
                    return true;
                }
            }
        }
        if (!batch.extract || batch.extract->stopped) {
            continue;
        }
        const std::size_t from = batch.extract->listing && batch.extract->next > 0
                                     ? batch.extract->next - 1
                                     : batch.extract->next;
        for (std::size_t i = from; i < batch.extract->archives.size(); ++i) {
            if (std::ranges::any_of(mounts, [&](const std::filesystem::path& mount) {
                    return path_inside_mount(batch.extract->archives[i].parent_path(), mount);
                })) {
                return true;
            }
        }
    }
    return false;
}

void Browser::unmount_place(const fs::Place& place) {
    if (!devices_.unmount || place.disk.volume.empty()) {
        return;
    }
    if (disk_busy(place, false)) {
        show_message(
            core::trf("“{}” cannot be unmounted while a file operation is using it", place.label),
            true);
        return;
    }
    bool was_read = false;
    for (const std::filesystem::path& mount : disk_mounts(place, false)) {
        was_read |= leave_disk(mount);
    }
    ++operations_;
    ask_disk(
        devices_.unmount, place.disk.volume, was_read,
        [this, name = place.label](const std::string& error) {
            --operations_;
            if (error == "in use") {
                show_message(core::trf("“{}” is in use: close the files open from it", name), true);
            } else if (!error.empty()) {
                show_message(
                    core::trf("“{}” could not be unmounted: {}", name, core::tr(error.c_str())),
                    true);
            } else {
                show_message(core::trf("“{}” unmounted", name), false);
            }
        });
}

void Browser::lock_place(const fs::Place& place) {
    if (!devices_.lock || place.disk.encrypted.empty()) {
        return;
    }
    if (disk_busy(place, false)) {
        show_message(
            core::trf("“{}” cannot be locked while a file operation is using it", place.label),
            true);
        return;
    }
    bool was_read = false;
    for (const std::filesystem::path& mount : disk_mounts(place, false)) {
        was_read |= leave_disk(mount);
    }
    ++operations_;
    lock_pending_.push_back(place.disk.encrypted);
    ask_disk(
        devices_.lock, place.disk.encrypted, was_read,
        [this, name = place.label, encrypted = place.disk.encrypted](const std::string& error) {
            --operations_;
            if (!error.empty()) {
                keep_open();
            }
            if (error == "in use") {
                show_message(core::trf("“{}” is in use: close the files open from it", name), true);
            } else if (!error.empty()) {
                show_message(
                    core::trf("“{}” could not be locked: {}", name, core::tr(error.c_str())), true);
            } else {
                show_message(core::trf("“{}” locked", name), false);
            }
            lock_settled(encrypted);
        });
}

void Browser::eject_place(const fs::Place& place) {
    if (!devices_.eject || place.disk.volume.empty()) {
        return;
    }
    if (disk_busy(place, true)) {
        show_message(
            core::trf("“{}” cannot be ejected while a file operation is using it", place.label),
            true);
        return;
    }
    bool was_read = false;
    for (const std::filesystem::path& mount : disk_mounts(place, true)) {
        was_read |= leave_disk(mount);
    }
    show_message(core::trf("Ejecting “{}”…", place.label), false);
    ++operations_;
    // Another volume on the same drive may be the encrypted one.
    const bool locks = std::ranges::any_of(
        places_, [](const fs::Place& other) { return !other.disk.encrypted.empty(); });
    const std::string pending =
        place.disk.encrypted.empty() ? place.disk.volume : place.disk.encrypted;
    if (locks) {
        lock_pending_.push_back(pending);
    }
    ask_disk(
        devices_.eject, place.disk.volume, was_read,
        [this, name = place.label, pending, image = place.disk.image](const std::string& error) {
            --operations_;
            if (!error.empty()) {
                keep_open();
            }
            if (error == "in use") {
                show_message(core::trf("“{}” is in use: close the files open from it", name), true);
            } else if (!error.empty()) {
                show_message(
                    core::trf("“{}” could not be ejected: {}", name, core::tr(error.c_str())),
                    true);
            } else if (image) {
                show_message(core::trf("“{}” unmounted", name), false);
            } else {
                show_message(core::trf("“{}” can be unplugged now", name), false);
            }
            lock_settled(pending);
        });
}

void Browser::pane_pointer(Pane& target, const ui::PointerEvent& event, Clock::time_point now) {
    switch (target.mode) {
        case Mode::columns:
            target.columns.pointer(event, now);
            break;
        case Mode::grid:
            target.grid.pointer(event, now);
            break;
        case Mode::details:
            target.details.pointer(event, now);
            break;
    }
}

void Browser::view_pointer(const ui::PointerEvent& event, Clock::time_point now) {
    pane_pointer(pane(), event, now);
}

std::shared_ptr<Folder> Browser::current_folder() const { return folder_of(pane()); }

bool Browser::key(const ui::KeyEvent& event, Clock::time_point now) {
    idle_trim_.note_activity();
    cancel_operation_result();
    note_location();  // the cursor of the folder the key may leave
    const bool waits = conflict_.is_open() && !conflict_asks();
    bool handled = false;
    // Any other event goes on without a copy: its text may be a character of a password.
    if (event.digit_keysym != XKB_KEY_NoSymbol) {
        std::uint16_t view_scope = scope::kColumns;
        if (pane().mode == Mode::grid) {
            view_scope = scope::kGrid;
        } else if (pane().mode == Mode::details) {
            view_scope = scope::kDetails;
        }
        std::uint16_t active_scope = view_scope;
        if (quick_look_.is_open()) {
            active_scope = static_cast<std::uint16_t>(scope::kQuickLook | view_scope);
        } else if (sidebar_.focused()) {
            active_scope = scope::kSidebar;
        }
        handled = take_key(resolve_shortcut(event, active_scope), now);
    } else {
        handled = take_key(event, now);
    }
    if (waits && conflict_asks()) {
        card_shown_at_ = now;
    }
    note_location();
    return handled;
}

bool Browser::take_key(const ui::KeyEvent& event, Clock::time_point now) {
    status_bar_.hide_tooltip();
    const bool types = !event.text.empty() && !event.modifiers.ctrl && !event.modifiers.alt;
    const bool goes_on =
        types && (now - typed_at_ < kTypingPause || now - card_shown_at_ < kCardPause);
    if (types) {
        typed_at_ = now;
    }
    if (quit_confirm_.is_open()) {
        return quit_confirm_.key(event);
    }
    if (passphrase_.is_open()) {
        // Before conflict_, which may open in the middle of typing.
        return passphrase_.key(event);
    }
    if (network_auth_.is_open()) {
        if (network_auth_.accepts_text() && text_field_key(event)) {
            return true;
        }
        return network_auth_.key(event, now);
    }
    if (drag_ && event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{}) {
        if (dnd_.cancel) {
            dnd_.cancel();
        }
        drag_ended();
        return true;
    }
    if (conflict_asks()) {
        // A copy waits for the answer: every key is the card's.
        if (!goes_on && !event.repeat) {
            conflict_.key(event);
        }
        if (!conflict_.is_open()) {
            typed_at_ = {};  // the next card may be answered at once
        }
        return true;
    }
    if (confirm_asks()) {
        return confirm_.key(event);
    }
    if (rename_panel_.is_open()) {
        return text_field_key(event) || rename_panel_.key(event);
    }
    if (disk_usage_panel_.is_open()) {
        return disk_usage_panel_.key(event, now);
    }
    if (operations_panel_.is_open()) {
        return operations_panel_.key(event, now);
    }
    if (settings_.is_open()) {
        if (command_for(event) == Command::show_settings) {
            settings_.close();
        } else if (!text_field_key(event)) {
            settings_.key(event);
        }
        return true;
    }
    found_after_.reset();  // a key while a file found is on its way: it stays shown, no more
    if (palette_.is_open()) {
        const Command command = command_for(event);
        if (command == Command::command_palette || command == Command::find_files ||
            command == Command::select_pattern) {
            // The same key closes it; another switches.
            const PaletteUse was = palette_use_;
            palette_.close();
            if (command == Command::find_files && was != PaletteUse::files) {
                open_finder();
            } else if (command == Command::command_palette && was != PaletteUse::commands) {
                open_palette();
            } else if (command == Command::select_pattern && was != PaletteUse::pattern) {
                open_pattern();
            }
        } else if (!text_field_key(event)) {
            palette_.key(event);  // every key is the palette's meanwhile
        }
        return true;
    }
    if (menu_.is_open()) {
        return menu_.key(event);  // every key is the menu's meanwhile
    }
    // While the path field is open every key is its, as the name editor's are; before the
    // picker's Escape, so the first one closes the field and not the dialog. New tab and close
    // tab go through as well: they close the field, the folder stays as it was, and the
    // command runs below as for any other key.
    if (path_entry_.active()) {
        const Command command = command_for(event);
        if (command == Command::new_tab || command == Command::close_tab) {
            path_entry_.close();
        } else {
            if (text_field_key(event)) {
                return true;  // Ctrl+C, Ctrl+X and Ctrl+V, as the other fields have them
            }
            return path_entry_.key(event);
        }
    }
    if (editor_.active()) {
        if (text_field_key(event)) {
            return true;
        }
        return editor_.key(event);  // every key is the name's meanwhile
    }
    if (sidebar_.renaming()) {
        if (text_field_key(event)) {
            return true;
        }
        return sidebar_.rename_key(event);  // every key is the bookmark's label meanwhile
    }
    const Command command = command_for(event);
    const auto run_command = [&] {
        // Holding Ctrl+V would otherwise start another paste on every key repeat.
        if (command == Command::paste && event.repeat) {
            return;
        }
        run(command, now);
    };
    if (event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{} && typing(now)) {
        stop_typing();  // before what else Escape does: cut marks, a file chooser's Cancel
        return true;
    }
    if (event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{} &&
        !cut_marks_.names.empty() && !shortcuts_.is_open() && !quick_look_.is_open() &&
        !sidebar_.focused()) {
        clipboard_ = {};  // Escape keeps cut entries where they are; the view gets it too
        cut_marks_ = {};
        redraw_();
        view_key(event, now);
        return true;
    }
    if (shortcuts_.is_open()) {
        if (command == Command::show_shortcuts ||
            (event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{})) {
            shortcuts_.close();
        } else {
            shortcuts_.key(event, now);
        }
        return true;  // nothing under them reacts meanwhile
    }
    if (command == Command::select_tab) {
        // Alt+1…9: the keysyms 1 to 9 follow each other.
        select_tab(static_cast<std::size_t>(event.keysym - XKB_KEY_1));
        return true;
    }
    if (quick_look_.is_open()) {
        if (command == Command::quick_look ||
            (event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{})) {
            quick_look_.close();
            return true;
        }
        // On a text page Home, End, Page Up and Page Down move through it; Ctrl+A selects its
        // text and Ctrl+C copies it (with nothing selected, Ctrl+C copies the shown file).
        if (quick_look_.text_key(event, now)) {
            return true;
        }
        if ((event.keysym == XKB_KEY_u || event.keysym == XKB_KEY_U) &&
            event.modifiers == ui::Modifiers{.ctrl = true}) {
            quick_look_.toggle_markdown_source();
            return true;
        }
        if ((event.keysym == XKB_KEY_a || event.keysym == XKB_KEY_A) &&
            event.modifiers == ui::Modifiers{.ctrl = true}) {
            if (quick_look_.shows_text()) {
                quick_look_.select_all_text();
            }
            return true;
        }
        if (command == Command::copy) {
            if (quick_look_.shows_text()) {
                if (std::string text = quick_look_.selected_text(); !text.empty()) {
                    copy_text(std::move(text));
                    return true;
                }
            }
            copy_shown();
            return true;
        }
        const bool open_key =
            ((event.keysym == XKB_KEY_o || event.keysym == XKB_KEY_O) &&
             event.modifiers == ui::Modifiers{.ctrl = true}) ||
            ((event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter) &&
             event.modifiers == ui::Modifiers{});
        if (open_key) {
            open_shown(now);
            return true;
        }
        if (command != Command::none) {
            if (command == Command::switch_pane && !is_split()) {
                return false;
            }
            run_command();
            return true;
        }
        // The rest moves the view underneath; Quick Look shows where it lands.
        const bool handled = view_key(event, now);
        quick_look_.follow(current_folder(), now);
        return handled;
    }
    if (pick_ && pick_bar_.saving() && event.keysym == XKB_KEY_Tab &&
        event.modifiers == ui::Modifiers{}) {
        pick_bar_.set_name_focused(!pick_bar_.name_focused());  // the name and the view
        return true;
    }
    if (pick_bar_.name_focused()) {
        if ((event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter) &&
            !event.modifiers.alt) {
            accept_pick();
            return true;
        }
        if (text_field_key(event)) {
            return true;
        }
        if (pick_bar_.name_key(event)) {
            sync_save_filter_from_name();
            return true;
        }
    }
    if (pick_ && event.keysym == XKB_KEY_Escape && event.modifiers == ui::Modifiers{}) {
        cancel_pick();
        return true;
    }
    if (pick_ && (event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter) &&
        event.modifiers == ui::Modifiers{.ctrl = true}) {
        accept_pick();
        return true;
    }
    // F2 and Alt+Up, Alt+Down edit the sidebar's bookmarks: never the view's, off a bookmark too.
    if (sidebar_.focused() && sidebar_.edit_key(event)) {
        return true;
    }
    // What is not listed for the sidebar is nothing there (Space: Quick Look shows the view's
    // entries).
    const bool ignored = (sidebar_.focused() && !listed(event, scope::kSidebar)) ||
                         (command == Command::switch_pane && !is_split());
    if (command != Command::none && !ignored) {
        run_command();
        return true;
    }
    if (sidebar_.focused()) {
        // The view does not see keys meanwhile.
        return listed(event, scope::kSidebar) && sidebar_.key(event);
    }
    if (type_key(event, now)) {
        return true;
    }
    const bool handled = view_key(event, now);
    if (handled) {
        stop_typing();
    }
    return handled;
}

void Browser::run(Command command, Clock::time_point now) {
    stop_typing();
    if (const std::string sum = info_pane_.selected_sum();
        command == Command::copy && !sum.empty()) {
        copy_text(sum, core::tr("Copied the SHA-256 sum"));
        return;
    }
    if (const std::shared_ptr<Folder> shown = current_folder(); shown && shown->is_trash()) {
        switch (command) {
            case Command::rename:
            case Command::batch_rename:
            case Command::new_folder:
            case Command::new_file:
            case Command::copy:
            case Command::cut:
            case Command::paste:
                show_message(core::tr("The trash only gives back: right click, Restore"), false);
                return;
            case Command::trash:
                erase();  // from the trash, only for good
                return;
            default:
                break;
        }
    }
    if (const std::shared_ptr<Folder> shown = current_folder(); shown && shown->is_archive()) {
        switch (command) {
            case Command::rename:
            case Command::batch_rename:
            case Command::new_folder:
            case Command::new_file:
            case Command::cut:
            case Command::paste:
            case Command::trash:
            case Command::erase:
                show_message(core::tr(kArchiveReadOnly), false);
                return;
            case Command::open_terminal:
                show_message(core::tr("A terminal cannot open inside an archive"), false);
                return;
            default:
                break;
        }
    }
    if (const std::shared_ptr<Folder> shown = current_folder(); shown && shown->is_phone()) {
        switch (command) {
            case Command::rename:
            case Command::batch_rename:
            case Command::new_folder:
            case Command::new_file:
            case Command::cut:
            case Command::paste:
            case Command::trash:
            case Command::erase:
                show_message(fs::phone_read_only_text(), true);
                return;
            default:
                break;
        }
    }
    switch (command) {
        case Command::none:
            break;
        case Command::columns_view:
            choose_mode(Mode::columns);
            break;
        case Command::grid_view:
            choose_mode(Mode::grid);
            break;
        case Command::details_view:
            choose_mode(Mode::details);
            break;
        case Command::toggle_info:
            set_info_visible(!info_visible_);
            break;
        case Command::toggle_sidebar:
            set_sidebar_visible(!sidebar_visible_);
            break;
        case Command::focus_sidebar:
            if (!sidebar_.focused()) {
                set_sidebar_visible(true);
            }
            sidebar_.set_focused(!sidebar_.focused());
            break;
        case Command::toggle_split:
            toggle_split();
            break;
        case Command::switch_pane:
            switch_pane();
            break;
        case Command::quick_look:
            if (quick_look_.is_open()) {
                quick_look_.close();
            } else {
                quick_look_.open(current_folder(), now);
            }
            break;
        case Command::show_shortcuts:
            shortcuts_.open();
            break;
        case Command::show_settings:
            open_settings();
            break;
        case Command::rename:
            start_rename();
            break;
        case Command::batch_rename:
            start_batch_rename();
            break;
        case Command::new_folder:
            quick_look_.close();
            new_folder();
            break;
        case Command::new_file:
            quick_look_.close();
            new_empty_file();
            break;
        case Command::copy:
            take_selection(false);
            break;
        case Command::copy_path:
            copy_path();
            break;
        case Command::cut:
            take_selection(true);
            break;
        case Command::paste:
            quick_look_.close();
            paste();
            break;
        case Command::trash:
            trash();
            break;
        case Command::erase:
            erase();
            break;
        case Command::undo:
            undo();
            break;
        case Command::redo:
            redo();
            break;
        case Command::stop_transfer:
            if (transfers_pending() > 0) {
                cancel_transfer();
            } else {
                show_message(core::tr("Nothing is being copied, moved or deleted"), false);
            }
            break;
        case Command::context_menu:
            open_menu_from_keyboard();
            break;
        case Command::back:
            back();
            break;
        case Command::forward:
            forward();
            break;
        case Command::path_entry:
            open_path_entry();
            break;
        case Command::toggle_hidden:
            set_show_hidden(!show_hidden_);
            break;
        case Command::new_tab:
            new_tab();
            break;
        case Command::close_tab:
            close_tab(active_);
            break;
        case Command::reopen_tab:
            reopen_tab();
            break;
        case Command::next_tab:
            select_tab((active_ + 1) % tabs_.size());
            break;
        case Command::previous_tab:
            select_tab((active_ + tabs_.size() - 1) % tabs_.size());
            break;
        case Command::select_tab:
            break;  // take_key: it needs the digit
        case Command::add_bookmark:
            if (const std::shared_ptr<Folder> shown = current_folder();
                shown && !refuse_results(*shown)) {
                add_to_sidebar({shown->path()});
            }
            break;
        case Command::open_terminal:
            open_terminal();
            break;
        case Command::command_palette:
            open_palette();
            break;
        case Command::find_files:
            open_finder();
            break;
        case Command::refresh:
            refresh_current_folder();
            break;
        case Command::select_pattern:
            open_pattern();
            break;
    }
}

bool Browser::open_selection() {
    const std::shared_ptr<Folder> folder = current_folder();
    const fs::Entry* const cursor = folder ? folder->cursor_entry() : nullptr;
    if (quick_look_.is_open() && (cursor == nullptr || cursor->name != quick_look_.shown())) {
        return false;
    }
    if (cursor == nullptr && folder && pick_ && !pick_->save && !pick_->folders) {
        if (folder->is_trash()) {
            show_message(core::tr("Restore it first to open it"), false);
            return true;
        }
        // The cursor lost its file (gone from the folder meanwhile) but the selection is still
        // there: the chooser takes what is selected.
        std::vector<std::filesystem::path> paths;
        for (const fs::Entry& entry : folder->entries()) {
            if (!entry.is_directory() && folder->is_selected(entry.name)) {
                paths.push_back(folder->path_of(entry));
            }
        }
        if (paths.empty()) {
            return false;
        }
        choose(std::move(paths));
        return true;
    }
    if (cursor == nullptr || cursor->is_directory()) {
        return false;
    }
    if (folder->is_trash()) {
        show_message(core::tr("Restore it first to open it"), false);
        return true;
    }
    if (folder->is_archive() && !pick_) {
        std::vector<fs::Entry> files;
        for (const fs::Entry& entry : folder->entries()) {
            if (!entry.is_directory() &&
                (!quick_look_.is_open() && folder->is_selected(cursor->name)
                     ? folder->is_selected(entry.name)
                     : entry.name == cursor->name)) {
                fs::Entry typed = entry;
                typed.mime = folder->mime_of(entry);
                files.push_back(std::move(typed));
            }
        }
        open_from_archive(*folder, std::move(files));
        return true;
    }
    // An archive the base engine reads opens as a folder (0.9.0); chosen as a file when picking.
    if (!pick_ && (quick_look_.is_open() || !folder->is_selected(cursor->name) ||
                   folder->selected_count() == 1)) {
        fs::Entry typed = *cursor;
        typed.mime = folder->mime_of(*cursor);
        if (opens_as_folder(typed)) {
            open(folder->path_of(*cursor));
            return true;
        }
    }
    if (!open_ && !pick_) {
        return false;
    }
    const auto with_type = [&folder](fs::Entry entry) {
        entry.mime = folder->mime_of(entry);
        return entry;
    };
    std::vector<fs::Entry> files;
    if (quick_look_.is_open() || !folder->is_selected(cursor->name)) {
        files.push_back(with_type(*cursor));
    } else {
        for (const fs::Entry& entry : folder->entries()) {
            if (!entry.is_directory() && folder->is_selected(entry.name)) {
                files.push_back(with_type(entry));
            }
        }
    }
    if (pick_ && pick_->save) {
        pick_bar_.set_name(cursor->name);  // Enter on a file: save over it (after asking)
        save_pick();
        return true;
    }
    if (pick_) {
        std::vector<std::filesystem::path> paths;
        paths.reserve(files.size());
        for (const fs::Entry& file : files) {
            paths.push_back(folder->path_of(file));
        }
        choose(std::move(paths));
        return true;
    }
    // The type from the content once the view knows it, from the name until then.
    const auto disc_image = [this](const fs::Entry& file) {
        const fs::MimeId type =
            file.mime != fs::kUnknownMime ? file.mime : mime_->by_name(file.name).mime;
        return is_disc_image(mime_->name(type));
    };
    if (files.size() == 1 && disc_image(files.front()) && devices_.mount_image) {
        mount_image(folder->path_of(files.front()));
        return true;
    }
    open_(folder->base(), std::move(files));
    return true;
}

void Browser::copy_shown() {
    const std::shared_ptr<Folder> folder = current_folder();
    const fs::Entry* const cursor = folder ? folder->cursor_entry() : nullptr;
    if (cursor == nullptr || cursor->name != quick_look_.shown()) {
        quick_look_.follow(folder);
        return;
    }
    if (folder->is_trash()) {
        show_message(core::tr("The trash only gives back: right click, Restore"), false);
        return;
    }
    take_entries(*folder, {cursor->name}, false);
}

void Browser::open_shown(Clock::time_point now) {
    const std::shared_ptr<Folder> folder = current_folder();
    const fs::Entry* const cursor = folder ? folder->cursor_entry() : nullptr;
    if (cursor == nullptr || cursor->name != quick_look_.shown()) {
        quick_look_.follow(folder, now);
        return;
    }
    if (pick_ || cursor->is_directory()) {
        ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        view_key(enter, now);
        quick_look_.follow(current_folder(), now);
        return;
    }
    if (folder->is_trash()) {
        show_message(core::tr("Restore it first to open it"), false);
        return;
    }
    fs::Entry typed = *cursor;
    typed.mime = folder->mime_of(*cursor);
    if (folder->is_archive()) {
        open_from_archive(*folder, {std::move(typed)});
        return;
    }
    if (opens_as_folder(typed)) {
        open(folder->path_of(*cursor));
        quick_look_.follow(current_folder(), now);
        return;
    }
    if (devices_.mount_image) {
        const fs::MimeId type =
            typed.mime != fs::kUnknownMime ? typed.mime : mime_->by_name(typed.name).mime;
        if (is_disc_image(mime_->name(type))) {
            mount_image(folder->path_of(typed));
            return;
        }
    }
    if (!open_) {
        return;
    }
    open_(folder->base(), {std::move(typed)});
}

void Browser::set_pick(Pick pick, Chosen chosen, std::function<void()> cancel) {
    status_bar_.hide_tooltip();
    pick_ = std::move(pick);
    chosen_ = std::move(chosen);
    cancel_ = std::move(cancel);
    Pick& now = *pick_;
    if (!now.files.empty()) {
        now.save = true;
        now.folders = true;  // a folder to save them into
    }
    if (!now.filters.empty()) {
        now.filter = std::min(now.filter, now.filters.size() - 1);
    }
    for (Choice& choice : now.choices) {
        const bool known = choice.options.empty()
                               ? choice.selected == "true" || choice.selected == "false"
                               : std::ranges::any_of(choice.options, [&choice](const auto& option) {
                                     return option.first == choice.selected;
                                 });
        if (!known) {
            choice.selected = choice.options.empty() ? "false" : choice.options.front().first;
        }
    }
    std::string accept = now.accept_label;
    if (accept.empty() && now.save) {
        accept = core::tr("Save");
    } else if (accept.empty()) {
        accept = now.folders ? core::tr("Select") : core::tr("Open");
    }
    pick_bar_.set_accept_label(accept);
    pick_bar_.set_save(now.save && now.files.empty() ? std::optional<std::string>{now.name}
                                                     : std::nullopt);
    pick_cursor_.clear();
    apply_pick_filter();
}

std::optional<std::size_t> Browser::pick_filter() const {
    if (!pick_ || pick_->filters.empty()) {
        return std::nullopt;
    }
    return pick_->filter;
}

void Browser::set_pick_filter(std::size_t index) {
    if (!pick_ || index >= pick_->filters.size() || index == pick_->filter) {
        return;
    }
    const std::size_t previous = pick_->filter;
    pick_->filter = index;
    apply_pick_filter();
    if (pick_->save && pick_->files.empty()) {
        const std::string extension = fs::primary_extension(pick_->filters.at(index), mime_.get());
        const std::string& current = pick_bar_.name();
        if (!extension.empty() && !current.empty()) {
            std::size_t cut_len =
                fs::matched_extension_length(pick_->filters.at(previous), current, mime_.get());
            if (cut_len == 0) {
                cut_len = fs::known_extension_length(current, mime_.get());
            }
            if (cut_len < current.size()) {
                const std::string stem = current.substr(0, current.size() - cut_len);
                if (!stem.empty() && stem != "." && stem != "..") {
                    pick_bar_.set_name(stem + extension);
                }
            }
        }
    }
}

void Browser::sync_save_filter_from_name() {
    if (!pick_ || !pick_->save || !pick_->files.empty() || pick_->filters.size() < 2) {
        return;
    }
    const std::string& name = pick_bar_.name();
    if (name.empty()) {
        return;
    }
    const std::size_t current_match =
        fs::matched_extension_length(pick_->filters.at(pick_->filter), name, mime_.get());
    std::size_t best_index = pick_->filter;
    std::size_t best_length = current_match;
    for (std::size_t i = 0; i < pick_->filters.size(); ++i) {
        if (i == pick_->filter) {
            continue;
        }
        const std::size_t length =
            fs::matched_extension_length(pick_->filters[i], name, mime_.get());
        if (length > best_length) {
            best_length = length;
            best_index = i;
        }
    }
    if (best_index != pick_->filter) {
        pick_->filter = best_index;
        apply_pick_filter();
    }
}

void Browser::set_pick_choice(std::size_t choice, std::string option) {
    if (!pick_ || choice >= pick_->choices.size()) {
        return;
    }
    pick_->choices[choice].selected = std::move(option);
    update_pick_items();
}

void Browser::apply_pick_filter() {
    if (!pick_) {
        return;
    }
    const Pick& pick = *pick_;
    only_ = {};
    if (pick.folders) {
        only_ = [](const fs::Entry& entry) { return entry.is_directory(); };
    } else if (!pick.filters.empty()) {
        const fs::FileFilter& filter = pick.filters.at(pick.filter);
        auto match = std::make_shared<const fs::FileFilterMatch>(filter, mime_);
        only_ = [match](const fs::Entry& entry) {
            return entry.is_directory() || match->passes(entry);
        };
    }
    for_each_pane([this](Pane& each) {
        each.columns.set_only(only_);
        each.grid.set_only(only_);
        each.details.set_only(only_);
    });
    update_pick_items();
}

void Browser::update_pick_items() {
    if (!pick_) {
        return;
    }
    const Pick& pick = *pick_;
    std::vector<PickBar::Item> items;
    if (!pick.filters.empty() && !pick.folders) {
        items.push_back({.text = pick.filters.at(pick.filter).label});
    }
    for (const Choice& choice : pick.choices) {
        if (choice.options.empty()) {
            items.push_back(
                {.text = choice.label, .checkbox = true, .checked = choice.selected == "true"});
            continue;
        }
        std::string shown = choice.selected;
        for (const auto& [id, label] : choice.options) {
            if (id == choice.selected) {
                shown = label;
            }
        }
        items.push_back({.text = choice.label.empty() ? shown : choice.label + ": " + shown});
    }
    pick_bar_.set_items(std::move(items));
    redraw_();
}

void Browser::pick_item(std::size_t item, float x, float y) {
    if (!pick_) {
        return;
    }
    const Pick& pick = *pick_;
    const bool has_filter = !pick.filters.empty() && !pick.folders;
    std::vector<MenuItem> items;
    if (has_filter && item == 0) {
        for (std::size_t i = 0; i < pick.filters.size(); ++i) {
            MenuItem entry;
            entry.id = "filter:" + std::to_string(i);
            entry.label = pick.filters[i].label;
            entry.radio = true;
            entry.checked = i == pick.filter;
            entry.action = [this, i] { set_pick_filter(i); };
            items.push_back(std::move(entry));
        }
        menu_.open(x, y, std::move(items), false);
        return;
    }
    const std::size_t index = item - (has_filter ? 1 : 0);
    if (index >= pick.choices.size()) {
        return;
    }
    const Choice& choice = pick.choices[index];
    if (choice.options.empty()) {
        set_pick_choice(index, choice.selected == "true" ? "false" : "true");
        return;
    }
    for (const auto& [id, label] : choice.options) {
        MenuItem entry;
        entry.id = "choice:" + id;
        entry.label = label;
        entry.radio = true;
        entry.checked = id == choice.selected;
        entry.action = [this, index, option = id] { set_pick_choice(index, option); };
        items.push_back(std::move(entry));
    }
    menu_.open(x, y, std::move(items), false);
}

void Browser::follow_pick_cursor() {
    if (!pick_ || !pick_bar_.saving()) {
        return;
    }
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    const std::string folder_key = folder->path().string() + '\0';
    const std::string key = folder_key + (cursor != nullptr ? cursor->name : std::string{});
    if (key == pick_cursor_) {
        return;
    }
    // Only a move inside the same folder: opening one never takes the name typed away.
    const bool same_folder = pick_cursor_.starts_with(folder_key);
    pick_cursor_ = key;
    if (same_folder && cursor != nullptr && !cursor->is_directory()) {
        pick_bar_.set_name(cursor->name);
        sync_save_filter_from_name();
    }
}

void Browser::accept_pick() {
    if (!pick_) {
        return;
    }
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return;
    }
    if (pick_->save && pick_->files.empty()) {
        save_pick();
        return;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    if (pick_->folders) {
        if (folder->is_trash()) {
            show_message(pick_->save ? core::tr("Nothing can be saved in the trash")
                                     : core::tr("Restore it first to open it"),
                         false);
            return;
        }
        if (pick_->save && folder->is_archive()) {
            show_message(core::tr("Nothing can be saved inside an archive"), false);
            return;
        }
        // The folders selected (one only without multiple), else the cursor's, else the one shown.
        std::vector<std::filesystem::path> paths;
        if (cursor != nullptr && cursor->is_directory()) {
            if (pick_->multiple && folder->is_selected(cursor->name)) {
                for (const fs::Entry& entry : folder->entries()) {
                    if (entry.is_directory() && folder->is_selected(entry.name)) {
                        paths.push_back(folder->path_of(entry));
                    }
                }
            } else {
                paths.push_back(folder->path_of(*cursor));
            }
        } else if (folder->is_search()) {
            refuse_results(*folder);
            return;
        } else {
            paths.push_back(folder->path());
        }
        if (pick_->save) {
            save_files_into(paths.front());
            return;
        }
        choose(std::move(paths));
        return;
    }
    if (cursor == nullptr) {
        const bool several = pick_->multiple;
        if (!open_selection()) {
            bool only_folders = false;
            for (const fs::Entry& entry : folder->entries()) {
                only_folders =
                    only_folders || (entry.is_directory() && folder->is_selected(entry.name));
            }
            std::string message = several ? core::tr("Choose files") : core::tr("Choose a file");
            if (only_folders) {
                message = core::tr("Folders cannot be chosen here, only files");
            }
            show_message(message, false);
        }
        return;
    }
    if (cursor->is_directory()) {
        // As Enter: into the folder.
        ui::KeyEvent enter;
        enter.keysym = XKB_KEY_Return;
        view_key(enter, Clock::now());
        return;
    }
    open_selection();
}

void Browser::cancel_pick() {
    pick_ask_job_.cancel();
    ++pick_ask_id_;
    pick_asking_.reset();
    pick_ask_key_.clear();
    confirm_exit(cancel_);
}

void Browser::save_pick() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!pick_ || !folder) {
        return;
    }
    const std::string raw_name = pick_bar_.name();
    if (raw_name.empty() || raw_name == "." || raw_name == "..") {
        show_message(core::tr("Type a name for the file"), false);
        pick_bar_.set_name_focused(true);
        return;
    }
    if (raw_name.find('/') != std::string::npos) {
        show_message(core::tr("A name cannot hold “/”"), true);
        pick_bar_.set_name_focused(true);
        return;
    }
    if (folder->is_trash()) {
        show_message(core::tr("Nothing can be saved in the trash"), false);
        return;
    }
    if (folder->is_archive()) {
        show_message(core::tr("Nothing can be saved inside an archive"), false);
        return;
    }
    if (refuse_writing(*folder)) {
        return;
    }
    const std::filesystem::path folder_path = folder->path();
    std::string key = folder_path.string();
    key.push_back('\0');
    key += raw_name;
    if (pick_asking_ && pick_ask_key_ == key) {
        // A share that does not answer holds the question: say so, Cancel still closes.
        show_message(core::trf("Still waiting for {} to answer", pick_asking_->string()), false);
        return;
    }
    sync_save_filter_from_name();
    std::string final_name = raw_name;
    if (!pick_->filters.empty()) {
        const fs::FileFilter& active = pick_->filters.at(pick_->filter);
        if (fs::matched_extension_length(active, final_name, mime_.get()) == 0 &&
            fs::known_extension_length(final_name, mime_.get()) == 0) {
            if (const std::string ext = fs::primary_extension(active, mime_.get()); !ext.empty()) {
                final_name += ext;
            }
        }
    }
    pick_ask_job_.cancel();
    const std::uint64_t id = ++pick_ask_id_;
    pick_asking_ = folder_path;
    pick_ask_key_ = std::move(key);

    struct SaveProbe {
        bool raw_is_dir{false};
        std::string refused;
        bool target_is_dir{false};
        bool target_exists{false};
    };

    pick_ask_job_ = watcher_.probe(
        folder_path,
        [folder_path, raw_name, final_name,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& token) {
            SaveProbe out;
            if (token.cancelled()) {
                return out;
            }
            std::error_code error;
            out.raw_is_dir = std::filesystem::is_directory(
                std::filesystem::status(folder_path / raw_name, error));
            if (out.raw_is_dir || token.cancelled()) {
                return out;
            }
            if (const std::optional<fs::FstabMount> missing =
                    fs::missing_mount(fs::kFstab, folder_path)) {
                out.refused = fs::unmounted_text(*missing);
                return out;
            }
            const std::filesystem::path target = folder_path / final_name;
            const std::string mounts = fs::read_proc_file(mountinfo);
            if (fs::is_phone_path(mounts, folder_path) || fs::is_phone_path(mounts, target)) {
                out.refused = fs::phone_read_only_text();
                return out;
            }
            if (token.cancelled()) {
                return out;
            }
            out.target_is_dir =
                std::filesystem::is_directory(std::filesystem::status(target, error));
            if (!out.target_is_dir) {
                out.target_exists =
                    std::filesystem::exists(std::filesystem::symlink_status(target, error));
                if (fs::is_other_short_name(folder_path, final_name)) {
                    out.refused = core::trf("{} already exists", final_name);
                }
            }
            return out;
        },
        [this, alive = alive_, id, folder_path, raw_name, final_name](const SaveProbe& out) {
            if (!*alive) {
                return;
            }
            if (id != pick_ask_id_) {
                return;
            }
            pick_asking_.reset();
            pick_ask_key_.clear();
            if (!pick_) {
                return;
            }
            const std::shared_ptr<Folder> shown = current_folder();
            if (!shown || shown->path() != folder_path || pick_bar_.name() != raw_name) {
                return;
            }
            if (out.raw_is_dir) {
                const std::string proposed = pick_->name;
                open(folder_path / raw_name);  // a folder's name: into it, as a chooser does
                pick_bar_.set_name(proposed);
                return;
            }
            if (final_name != raw_name) {
                pick_bar_.set_name(final_name);
            }
            if (!out.refused.empty()) {
                show_message(out.refused, true);
                return;
            }
            if (out.target_is_dir) {
                show_message(core::trf("A folder named “{}” already exists", final_name), true);
                pick_bar_.set_name_focused(true);
                return;
            }
            const std::filesystem::path target = folder_path / final_name;
            if (!out.target_exists) {
                choose({target});
                return;
            }
            confirm_.open(
                core::trf("Replace “{}”?", final_name),
                core::trf("A file with this name is already in {}.",
                          folder_path.filename().string()),
                core::tr("Replace"),
                [this, folder_path, target, final_name](bool confirmed) {
                    if (!confirmed) {
                        return;
                    }
                    confirm_save_replace(folder_path, target, final_name);
                },
                core::tr("The application writes its file over it."));
        });
}

void Browser::confirm_save_replace(const std::filesystem::path& folder_path,
                                   const std::filesystem::path& target, const std::string& name) {
    if (!pick_) {
        return;
    }
    pick_ask_job_.cancel();
    const std::uint64_t id = ++pick_ask_id_;
    pick_asking_ = folder_path;
    pick_ask_key_ = folder_path.string();
    pick_ask_key_.push_back('\0');
    pick_ask_key_ += "replace";
    pick_ask_key_.push_back('\0');
    pick_ask_key_ += name;

    struct ReplaceProbe {
        bool is_dir{false};
        std::string refused;
    };

    pick_ask_job_ = watcher_.probe(
        folder_path,
        [folder_path, target,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& token) {
            ReplaceProbe out;
            if (token.cancelled()) {
                return out;
            }
            const std::string mounts = fs::read_proc_file(mountinfo);
            if (fs::is_phone_path(mounts, folder_path) || fs::is_phone_path(mounts, target)) {
                out.refused = fs::phone_read_only_text();
                return out;
            }
            std::error_code ignored;
            out.is_dir = std::filesystem::is_directory(std::filesystem::status(target, ignored));
            return out;
        },
        [this, alive = alive_, id, folder_path, target, name](const ReplaceProbe& out) {
            if (!*alive) {
                return;
            }
            if (id != pick_ask_id_) {
                return;
            }
            pick_asking_.reset();
            pick_ask_key_.clear();
            if (!pick_) {
                return;
            }
            const std::shared_ptr<Folder> shown = current_folder();
            if (!shown || shown->path() != folder_path || pick_bar_.name() != name) {
                return;
            }
            if (!out.refused.empty()) {
                show_message(out.refused, true);
                return;
            }
            if (out.is_dir) {
                show_message(core::trf("A folder named “{}” already exists", name), true);
                pick_bar_.set_name_focused(true);
                return;
            }
            choose({target});
        });
}

void Browser::save_files_into(const std::filesystem::path& folder) {
    if (!pick_ || !folder.is_absolute()) {
        return;
    }
    const std::shared_ptr<Folder> shown = current_folder();
    const std::filesystem::path shown_path = shown ? shown->path() : std::filesystem::path{};
    std::string key = folder.string();
    key.push_back('\0');
    key += "files";
    if (pick_asking_ && pick_ask_key_ == key) {
        show_message(core::trf("Still waiting for {} to answer", pick_asking_->string()), false);
        return;
    }
    pick_ask_job_.cancel();
    const std::uint64_t id = ++pick_ask_id_;
    pick_asking_ = folder;
    pick_ask_key_ = std::move(key);

    struct SaveFilesProbe {
        std::string refused;
        std::vector<std::filesystem::path> paths;
        std::vector<std::string> there;
    };

    pick_ask_job_ = watcher_.probe(
        folder,
        [folder, files = pick_->files,
         mountinfo = place_sources_.mountinfo](const core::CancelToken& token) {
            SaveFilesProbe out;
            if (token.cancelled()) {
                return out;
            }
            if (const std::optional<fs::FstabMount> missing =
                    fs::missing_mount(fs::kFstab, folder)) {
                out.refused = fs::unmounted_text(*missing);
                return out;
            }
            const std::string mounts = fs::read_proc_file(mountinfo);
            if (fs::is_phone_path(mounts, folder)) {
                out.refused = fs::phone_read_only_text();
                return out;
            }
            if (token.cancelled()) {
                return out;
            }
            out.paths.reserve(files.size());
            for (const std::string& name : files) {
                if (token.cancelled()) {
                    return out;
                }
                const std::filesystem::path target = folder / name;
                std::error_code error;
                const std::filesystem::file_status st =
                    std::filesystem::symlink_status(target, error);
                if ((std::filesystem::is_symlink(st) || std::filesystem::exists(st)) &&
                    fs::is_phone_path(mounts, target)) {
                    out.refused = fs::phone_read_only_text();
                    return out;
                }
                if (fs::is_other_short_name(folder, name)) {
                    out.refused = core::trf("{} already exists", name);
                    return out;
                }
                if (std::filesystem::exists(st)) {
                    out.there.push_back(name);
                }
                out.paths.push_back(target);
            }
            return out;
        },
        [this, alive = alive_, id, folder, shown_path](SaveFilesProbe out) {
            if (!*alive) {
                return;
            }
            if (id != pick_ask_id_) {
                return;
            }
            pick_asking_.reset();
            pick_ask_key_.clear();
            if (!pick_) {
                return;
            }
            const std::shared_ptr<Folder> now = current_folder();
            if (!now || now->path() != shown_path) {
                return;
            }
            if (!out.refused.empty()) {
                show_message(out.refused, true);
                return;
            }
            save_files_mounted(folder, std::move(out.paths), std::move(out.there));
        });
}

void Browser::save_files_mounted(const std::filesystem::path& folder,
                                 std::vector<std::filesystem::path> paths,
                                 std::vector<std::string> there) {
    if (there.empty()) {
        choose(std::move(paths));
        return;
    }
    std::string detail =
        there.size() == 1
            ? core::trf("“{}” already in {}.", there.front(), folder.filename().string())
            : core::trf("“{}” and {} more already in {}.", there.front(), there.size() - 1,
                        folder.filename().string());
    confirm_.open(
        core::trnf("Replace a file?", "Replace {} files?", there.size(), there.size()),
        std::move(detail), core::tr("Replace"),
        [this, paths = std::move(paths)](bool confirmed) mutable {
            if (confirmed) {
                choose(std::move(paths));
            }
        },
        core::tr("The application writes its files over them."));
}

void Browser::choose(std::vector<std::filesystem::path> paths) {
    if (!pick_ || paths.empty()) {
        return;
    }
    if (!pick_->multiple && !pick_->save && paths.size() > 1) {
        show_message(pick_->folders ? core::tr("Choose one folder") : core::tr("Choose one file"),
                     false);
        return;
    }
    if (const std::shared_ptr<Folder> shown = current_folder(); shown && shown->is_trash()) {
        show_message(core::tr("Restore it first to open it"), false);
        return;
    }
    if (const std::shared_ptr<Folder> shown = current_folder(); shown && shown->is_archive()) {
        show_message(core::tr("What is inside an archive cannot be chosen"), false);
        return;  // the application would get paths that are not on disk
    }
    if (std::ranges::any_of(
            paths, [](const std::filesystem::path& path) { return !path.is_absolute(); })) {
        return;
    }
    Picked picked;
    picked.paths = std::move(paths);
    picked.filter = pick_filter();
    for (const Choice& choice : pick_->choices) {
        picked.choices.emplace_back(choice.id, choice.selected);
    }
    confirm_exit([this, picked = std::move(picked)] {
        if (chosen_) {
            chosen_(picked);
        }
    });
}

void Browser::open_terminal() {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder || !terminal_) {
        return;
    }
    if (folder->is_trash()) {
        show_message(core::tr("Restore it first to open it"), false);
        return;
    }
    if (folder->is_archive()) {
        show_message(core::tr("A terminal cannot open inside an archive"), false);
        return;
    }
    if (quick_look_.is_open() && targets(*folder).empty()) {
        return;
    }
    const fs::Entry* const cursor = folder->cursor_entry();
    terminal_(cursor != nullptr && cursor->is_directory() ? folder->path_of(*cursor)
                                                          : folder->base());
}

bool Browser::type_key(const ui::KeyEvent& event, Clock::time_point now) {
    const std::shared_ptr<Folder> folder = current_folder();
    if (!folder) {
        return false;
    }
    const std::filesystem::path& where = folder->path();
    if (event.keysym == XKB_KEY_BackSpace && event.modifiers == ui::Modifiers{}) {
        const std::string before = type_ahead_.text();
        if (!type_ahead_.erase(where, now, event.repeat)) {
            return false;  // the parent folder
        }
        if (type_ahead_.text().empty()) {
            if (status_bar_.message() == before) {
                status_bar_.clear_message();
            }
            return true;
        }
    } else if (!typed_character(event) || !type_ahead_.type(where, event.text, now)) {
        return false;
    }
    const std::optional<std::size_t> found = first_starting(folder->entries(), type_ahead_.text());
    if (found) {
        folder->set_cursor(found);
    }
    status_bar_.show_message(type_ahead_.text(), !found, TypeAhead::kPause);
    return true;
}

bool Browser::typing(Clock::time_point now) const {
    const std::shared_ptr<Folder> folder = current_folder();
    return folder && type_ahead_.active(folder->path(), now);
}

void Browser::stop_typing() {
    if (type_ahead_.text().empty()) {
        return;
    }
    if (status_bar_.message() == type_ahead_.text()) {
        status_bar_.clear_message();
    }
    type_ahead_.clear();
}

bool Browser::view_key(const ui::KeyEvent& event, Clock::time_point now) {
    if ((event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter) &&
        event.modifiers == ui::Modifiers{} && open_selection()) {
        return true;  // a file: its application; a folder goes on to the view
    }
    // Only what the shortcuts list reaches the view.
    switch (pane().mode) {
        case Mode::columns:
            return listed(event, scope::kColumns) && pane().columns.key(event, now);
        case Mode::grid:
            return listed(event, scope::kGrid) && pane().grid.key(event, now);
        case Mode::details:
            return listed(event, scope::kDetails) && pane().details.key(event, now);
    }
    return false;
}

}  // namespace nordend::views
