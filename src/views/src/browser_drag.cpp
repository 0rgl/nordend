#include <algorithm>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"

// Folders that open while files are dragged over them ([view] open_on_drag), and the way back.
namespace nordend::views {
namespace {

// A folder that answers. Mounts nothing: an automount still waiting is left alone. On the thread
// of folder's mount.
bool can_open(const std::filesystem::path& folder, const std::filesystem::path& mountinfo) {
    const std::string mounts = fs::read_proc_file(mountinfo);
    const std::filesystem::path real = fs::resolve_local_path(mounts, folder);
    if (real.empty() || fs::mount_type_at(mounts, real) == "autofs") {
        return false;
    }
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    return true;
}

}  // namespace

std::optional<Browser::HoverSpot> Browser::hover_spot() const {
    if (!open_on_drag_ || overlay_open() || editor_.active() || path_entry_.active() ||
        sidebar_.renaming()) {
        return std::nullopt;
    }
    HoverSpot spot;
    if (const std::optional<std::size_t> index = tab_bar_.tab_at(drop_x_, drop_y_)) {
        if (*index == active_ || *index >= tabs_.size()) {
            return std::nullopt;
        }
        const Tab& tab = tabs_.at(*index);
        const std::shared_ptr<Folder> shown =
            folder_of(tab.secondary_active && tab.secondary ? *tab.secondary : *tab.primary);
        if (!shown || shown->is_archive()) {
            return std::nullopt;
        }
        spot = {.folder = shown->path(), .entry = {}, .tab = tab.primary->serial};
    } else {
        const std::optional<DropTarget> target = drop_target_at(drop_x_, drop_y_);
        const bool view = target && !target->mark.directory.empty();
        if (!target || target->bookmark || (view && target->mark.name.empty())) {
            return std::nullopt;
        }
        if (target->place) {
            const fs::Place* const place = sidebar_.place_under(drop_x_, drop_y_);
            if (place == nullptr || !place->disk.mounted ||
                (!place->network.uri.empty() && !place->network.mounted)) {
                return std::nullopt;
            }
        }
        spot = {.folder = target->folder, .entry = target->mark.name, .tab = {}};
        const Pane& at = pane_at(drop_x_, drop_y_);
        const std::shared_ptr<Folder> shown = folder_of(view ? at : pane());
        if (shown && shown->path() == spot.folder) {
            return std::nullopt;
        }
        for (std::size_t i = 0; view && at.mode == Mode::columns && i < at.columns.column_count();
             ++i) {
            if (at.columns.column(i).path() == spot.folder) {
                return std::nullopt;  // open beside it already
            }
        }
    }
    if (fs::is_trash(spot.folder) || fs::is_search(spot.folder)) {
        return std::nullopt;
    }
    if (drag_) {
        for (const std::string& name : drag_->names) {
            const std::filesystem::path inside =
                spot.folder.lexically_relative(drag_->directory / name);
            if (!inside.empty() && *inside.begin() != "..") {
                return std::nullopt;
            }
        }
    }
    return spot;
}

const Pane& Browser::pane_at(float x, float y) const {
    const Tab& tab = tabs_.at(active_);
    if (tab.secondary && left_pane_area_.contains(x, y)) {
        return *tab.primary;
    }
    if (tab.secondary && right_pane_area_.contains(x, y)) {
        return *tab.secondary;
    }
    return pane();
}

std::optional<Browser::ListOffset> Browser::list_offset() {
    const std::optional<ViewHit> hit = view_hit(drop_x_, drop_y_);
    if (!hit) {
        return std::nullopt;
    }
    Tab& tab = tabs_.at(active_);
    Pane& at = tab.secondary && &pane_at(drop_x_, drop_y_) == tab.secondary.get() ? *tab.secondary
                                                                                  : *tab.primary;
    if (at.mode == Mode::grid) {
        return ListOffset{.folder = hit->folder, .offset = at.grid.scroller().offset()};
    }
    if (at.mode == Mode::details) {
        return ListOffset{.folder = hit->folder, .offset = at.details.scroller().offset()};
    }
    for (std::size_t i = 0; i < at.columns.column_count(); ++i) {
        if (at.columns.column(i).shared_folder() == hit->folder) {
            return ListOffset{.folder = hit->folder,
                              .offset = at.columns.column(i).scroller().offset()};
        }
    }
    return std::nullopt;
}

void Browser::stop_hover() {
    loop_.remove(std::exchange(hover_.timer, 0));
    if (hover_.look) {
        hover_.look->cancel();
        hover_.look.reset();
    }
    hover_.over.reset();
}

void Browser::follow_hover() {
    if (hover_.landing) {
        return;
    }
    std::optional<HoverSpot> spot = hover_spot();
    if (spot == hover_.over) {
        return;
    }
    stop_hover();
    hover_.over = std::move(spot);
    if (hover_.over) {
        hover_.timer = loop_.add_timer(drag_times_.rest, std::chrono::milliseconds{0}, [this] {
            hover_.timer = 0;
            look_at_hovered();
        });
    }
}

void Browser::look_at_hovered() {
    const HoverSpot spot = *hover_.over;
    hover_.look = watcher_.probe(
        spot.folder,
        [folder = spot.folder, mountinfo = place_sources_.mountinfo](
            const core::CancelToken& /*token*/) { return can_open(folder, mountinfo); },
        [this, alive = alive_, spot](bool opens) {
            if (!*alive) {
                return;
            }
            hover_.look.reset();
            if (opens && hover_spot() == spot) {  // the view may have changed under the pointer
                open_hovered(spot);
            }
        });
}

void Browser::open_hovered(const HoverSpot& spot) {
    if (!hover_.from) {
        hover_.from = pane().serial;
    }
    if (spot.tab) {
        if (const auto found = find_pane(*spot.tab)) {
            select_tab(found->first);
        }
    } else {
        if (!spot.entry.empty()) {
            activate_pane_at(drop_x_, drop_y_);
        }
        auto left = std::ranges::find(hover_.left, pane().serial, &LeftPane::serial);
        if (left == hover_.left.end()) {
            hover_.left.push_back({.serial = pane().serial,
                                   .pane = nullptr,
                                   .history = pane().history,
                                   .here = pane().here});
            left = std::prev(hover_.left.end());
        }
        if (!spot.entry.empty() && pane().mode == Mode::columns) {
            pane().columns.open_beside(spot.folder.parent_path(), spot.entry);
        } else {
            leave_pane();
            Tab& tab = tabs_.at(active_);
            std::unique_ptr<Pane>& slot =
                tab.secondary_active && tab.secondary ? tab.secondary : tab.primary;
            std::unique_ptr<Pane> fresh = make_pane(slot.get());
            fresh->serial = slot->serial;
            fresh->chosen = slot->chosen;
            fresh->history = slot->history;
            fresh->here = slot->here;
            fresh->mode = slot->mode;
            fresh->mode = mode_for(*fresh, spot.folder);
            slot.swap(fresh);
            if (!left->pane) {
                left->pane = std::move(fresh);
            }
            sync_pane_info(tab);
            open(spot.folder);
        }
        note_location();
    }
    stop_hover();
    hover_.landing = Landing{.opened = spot.tab ? std::filesystem::path{} : spot.folder,
                             .opened_x = drop_x_,
                             .opened_y = drop_y_};
    enter_pane();
    move_drag();
}

void Browser::settle_landing() {
    if (!hover_.landing || hover_.landing->still) {
        return;
    }
    const Pane& shown = pane();
    const bool loading = shown.mode == Mode::columns ? shown.columns.loading()
                         : shown.mode == Mode::grid  ? shown.grid.loading()
                                                     : shown.details.loading();
    if (loading || pane_animating(shown)) {
        return;  // drawn again when it is done
    }
    hover_.landing->still = Clock::now();
    hover_.landing->still_x = drop_x_;
    hover_.landing->still_y = drop_y_;
    hover_.timer = loop_.add_timer(drag_times_.settle, std::chrono::milliseconds{0}, [this] {
        hover_.timer = 0;
        move_drag();
    });
}

std::optional<Browser::DropTarget> Browser::landing_target() {
    const Landing& landing = *hover_.landing;
    const auto far_from = [this](float x, float y) {
        return std::hypot(drop_x_ - x, drop_y_ - y) >= kDragSettleMove;
    };
    if (landing.still && Clock::now() - *landing.still >= drag_times_.settle &&
        far_from(landing.still_x, landing.still_y)) {
        hover_.landing.reset();
        return drop_target_at(drop_x_, drop_y_);
    }
    if (landing.opened.empty()) {
        return std::nullopt;
    }
    if (far_from(landing.opened_x, landing.opened_y)) {
        const std::optional<ViewHit> hit = view_hit(drop_x_, drop_y_);
        if (!hit || hit->folder->path() != landing.opened) {
            return std::nullopt;
        }
    }
    return DropTarget{.folder = landing.opened,
                      .mark = {.directory = landing.opened, .name = {}},
                      .place = {},
                      .crumb = {}};
}

void Browser::end_hover(const std::optional<DropTarget>& taken) {
    stop_hover();
    hover_.landing.reset();
    if (!hover_.from) {
        return;
    }
    const std::uint64_t from = *std::exchange(hover_.from, std::nullopt);
    std::vector<LeftPane> all = std::exchange(hover_.left, {});
    // Dropped in a view: its pane stays where it is. Elsewhere (the sidebar, a step of the
    // breadcrumb): what was opened on the way served its purpose.
    std::optional<std::uint64_t> kept;
    if (taken && !taken->mark.directory.empty()) {
        kept = pane_at(drop_x_, drop_y_).serial;
    }
    leave_pane();
    for (LeftPane& left : all) {
        const auto found = find_pane(left.serial);
        if (!found) {
            continue;  // closed meanwhile
        }
        Tab& tab = tabs_.at(found->first);
        std::unique_ptr<Pane>& slot = found->second ? tab.secondary : tab.primary;
        if (left.serial == kept) {
            slot->columns.keep_opened();
            continue;
        }
        if (left.pane) {
            slot.swap(left.pane);
        }
        slot->columns.undo_opened();
        slot->history = std::move(left.history);
        slot->here = left.here;
        sync_pane_info(tab);
    }
    if (!kept) {
        if (const auto found = find_pane(from)) {
            active_ = found->first;
            tabs_.at(active_).secondary_active = found->second;
        }
    }
    enter_pane();
}

void Browser::pull_drag_back() {
    if (!hover_.from && !drop_to_) {
        return;
    }
    end_hover(std::nullopt);
    show_drop_target(std::nullopt);
    hover_.landing = Landing{.opened = {}, .opened_x = drop_x_, .opened_y = drop_y_};
    redraw_();
}

}  // namespace nordend::views
