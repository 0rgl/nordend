#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/cut_marks.hpp"
#include "nordend/views/drop_mark.hpp"
#include "nordend/views/edit_slot.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/grid_size.hpp"
#include "nordend/views/info_pane.hpp"
#include "nordend/views/scroll_bar.hpp"
#include "nordend/views/thumbnails.hpp"

namespace nordend::views {

// One folder as a grid of cells (a large icon, the name under it), filled row by row and scrolled
// vertically. Only the rows inside the viewport are drawn. The cells stretch to fill the width;
// their size follows the icon size, which Ctrl+plus/minus (or Ctrl+wheel) change and Ctrl+0
// resets. Images and raw files show their thumbnail in the icon's place once it is ready.
//
// Keys: arrows move the cursor (Up/Down by a row), Page Up/Down by a screenful, Home/End to the
// ends; Shift, Ctrl, Ctrl+Space, Ctrl+A and Escape select as in the column view. Enter (or
// Alt+Down, or a double click) opens the folder under the cursor; Backspace and Alt+Up open the
// parent, with the cursor on where we were.
//
// Loop thread only. Must not outlive the loop, pool or watcher.
class GridView {
public:
    using Clock = ui::Scroller::Clock;

    static constexpr float kPadding = 16.0F;          // around the grid
    static constexpr float kIconTop = 12.0F;          // from the cell's top to the icon
    static constexpr float kNameGap = 8.0F;           // between the icon and the name
    static constexpr float kCellExtraWidth = 56.0F;   // a cell is the icon plus this, at least
    static constexpr float kCellExtraHeight = 52.0F;  // icon plus the gaps and one line of name
    static constexpr float kTextSize = 13.0F;
    static constexpr float kMaxFallbackIconSize = 256.0F;

    // thumbnails may be nullptr: icons only.
    GridView(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
             std::shared_ptr<const fs::MimeDatabase> mime, std::function<void()> redraw,
             std::function<void(ui::CursorShape)> set_cursor, Thumbnails* thumbnails = nullptr,
             InfoPane* info_pane = nullptr);

    // Shows folder as it is (cursor and selection), the cursor in sight.
    void show(std::shared_ptr<Folder> folder);

    // Shows directory, no cursor.
    void open(const std::filesystem::path& directory);

    // The folder shown; nullptr before show() or open().
    [[nodiscard]] const std::shared_ptr<Folder>& folder() const noexcept { return folder_; }

    // Dotfiles listed or left out (hidden at first), in the folder shown and the ones it opens.
    void set_show_hidden(bool show);

    // Only what a file chooser's filter passes, in every folder shown (empty: everything).
    void set_only(fs::Listing::Only only);

    // The cells' size (kGridIconSizes[index]), as the window sets it: no zoom handler call.
    void set_size_index(std::size_t index);

    [[nodiscard]] std::size_t size_index() const noexcept { return size_; }

    // Ctrl+plus/minus/0 and Ctrl+wheel changed the size: the window makes it every grid's.
    void set_zoom_handler(std::function<void(std::size_t)> zoomed) { zoomed_ = std::move(zoomed); }

    // The order of every folder the grid shows, now and later (the window's: Browser::set_sort).
    void set_order(const fs::SortOrder& order);

    // Where a drag over the window would drop (the browser's).
    void set_drop_mark(const DropMark* drop) { drop_ = drop; }

    // The folder and the entry at a window point, as last drawn; nullopt off the entries' area.
    [[nodiscard]] std::optional<ViewHit> hit(float x, float y) const;

    // A rubber band over folder's entries: where it runs (nullopt when folder is not shown),
    // the entries a band in content points touches, and scrolling under it by pixels.
    [[nodiscard]] std::optional<BandLane> band_lane(const Folder& folder) const;
    [[nodiscard]] std::vector<std::size_t> band_entries(const Folder& folder,
                                                        const ui::Rect& content) const;
    void band_scroll(const Folder& folder, float pixels);

    // Lays out and draws into bounds at time now (advancing the scroll animation).
    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    // A scroll animation is running: the window should keep drawing frames.
    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    void pointer(const ui::PointerEvent& event, Clock::time_point now);
    // false when event is not one of its keys.
    bool key(const ui::KeyEvent& event, Clock::time_point now);

    // Called on a double click on a file (not a folder): the browser opens the selection.
    void set_open_handler(std::function<void()> open) { open_ = std::move(open); }

    // A right click on an entry (selected first, unless it was), on empty space (the selection
    // cleared) or on the info pane: menu(x, y) opens the context menu there.
    void set_menu_handler(std::function<void(float x, float y)> menu) { menu_ = std::move(menu); }

    // Where a context menu opened from the keyboard goes: by the cursor's entry, when it is shown.
    [[nodiscard]] std::optional<std::pair<float, float>> cursor_anchor() const;

    // The name being edited, which the view leaves for the editor to draw (the browser's).
    void set_edit_slot(EditSlot* edit) { edit_ = edit; }

    // The entries cut and not pasted yet, drawn faded (the browser's).
    void set_cut_marks(const CutMarks* cut) { cut_ = cut; }

    void set_mount_table(std::filesystem::path path) { mount_table_ = std::move(path); }

    // The folder has loaded and its cursor landed (snapshots, tests).
    [[nodiscard]] bool loading() const;

    [[nodiscard]] float icon_size() const { return static_cast<float>(kGridIconSizes.at(size_)); }

    // Cells per row in the last layout (1 before the first draw).
    [[nodiscard]] std::size_t columns() const noexcept { return columns_; }

    [[nodiscard]] ui::Scroller& scroller() noexcept { return scroller_; }

    // Height of a cell at the current icon size.
    [[nodiscard]] float cell_height() const;

    // Shows or hides the info pane (Ctrl+I in the browser).
    void set_info_visible(bool visible);

    void set_info_pane(InfoPane* info_pane) noexcept { info_pane_ = info_pane; }

    void set_folder_release_handler(std::function<void(std::size_t)> handler) {
        folder_release_ = std::move(handler);
    }

    void set_folder_load_handler(std::function<void(std::shared_ptr<Folder>)> handler) {
        folder_load_ = std::move(handler);
    }

    [[nodiscard]] bool info_visible() const noexcept { return info_visible_; }

private:
    void right_click(float x, float y);
    void enter();
    void go_up();
    void zoom(std::size_t size);
    void keep_place();
    void layout(float width);
    [[nodiscard]] float drawn_icon_size() const;
    void reveal_cursor(Folder::Reveal reveal, Clock::time_point now);
    [[nodiscard]] std::size_t rows() const;
    [[nodiscard]] float row_top(std::size_t row) const;  // content coordinates
    [[nodiscard]] std::optional<std::size_t> cell_at(float x, float y) const;
    // The point is on cell index's icon or name, as last drawn.
    [[nodiscard]] bool on_item(std::size_t index, float x, float y) const;
    void update_hover();
    [[nodiscard]] bool on_pane_edge(float x, float y) const;

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    fs::DirectoryWatcher& watcher_;
    std::shared_ptr<const fs::MimeDatabase> mime_;
    std::function<void()> redraw_;
    std::function<void()> open_;
    std::function<void(float, float)> menu_;
    std::function<void(std::size_t)> folder_release_;
    std::function<void(std::shared_ptr<Folder>)> folder_load_;
    EditSlot* edit_{nullptr};
    const CutMarks* cut_{nullptr};
    Thumbnails* thumbnails_;
    bool info_visible_{true};
    InfoPane* info_pane_;
    std::function<void(ui::CursorShape)> set_cursor_;

    // Dragging the info pane's edge: where the pointer and the width started.
    struct PaneDrag {
        float start_x;
        float start_width;
    };

    std::optional<PaneDrag> pane_drag_;
    bool over_pane_edge_{false};
    float pane_edge_{-1.0F};  // x of the info pane's edge as last drawn; < 0 without a pane

    std::shared_ptr<Folder> folder_;
    std::filesystem::path mount_table_{"/proc/self/mountinfo"};
    bool show_hidden_{false};
    fs::Listing::Only only_;
    fs::SortOrder order_;
    const DropMark* drop_{nullptr};
    ui::Scroller scroller_;
    ScrollBar scroll_bar_{ScrollBar::Axis::vertical, 5.0F};  // clear of the info pane's edge
    std::size_t size_{kUsualGridSize};
    std::function<void(std::size_t)> zoomed_;
    std::size_t columns_{1};
    float cell_width_{0.0F};

    // A zoom keeps this entry where it was on screen (its row's top, viewport coordinates).
    struct Anchor {
        std::size_t index;
        float screen_y;
    };

    std::optional<Anchor> anchor_;
    float zoom_wheel_{0.0F};  // Ctrl+wheel notches not yet turned into a step

    ui::Rect area_{};  // where the cells were last drawn
    float pointer_x_{0.0F};
    float pointer_y_{0.0F};
    bool pointer_inside_{false};
    std::optional<std::size_t> hovered_;
    // The width of each drawn cell's name, from item_first_ on: a press on the icon or the name
    // drags the entry, elsewhere in the cell it starts a band.
    std::vector<float> name_width_;
    std::vector<float> picture_size_;  // thumbnail square or capped fallback icon, per drawn cell
    std::size_t item_first_{0};
};

}  // namespace nordend::views
