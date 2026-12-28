#pragma once

#include <cstddef>
#include <cstdint>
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
#include "nordend/views/column.hpp"
#include "nordend/views/cut_marks.hpp"
#include "nordend/views/drop_mark.hpp"
#include "nordend/views/edit_slot.hpp"
#include "nordend/views/info_pane.hpp"
#include "nordend/views/list_size.hpp"
#include "nordend/views/scroll_bar.hpp"

namespace nordend::views {

// Miller columns, as in Finder: each column is a folder, and the entry under its cursor is shown
// in the column to its right (a folder) or in an info pane (a file). One column has the keyboard
// focus.
//
// Keys: Up/Down, Page Up/Down, Home/End move the cursor in the focused column; Right or Enter
// enter the folder under the cursor; Left goes back one column, and from the first column opens
// the parent folder as a new first column (Backspace and Alt+Up do the same). A click puts the
// cursor on a row. Columns are resized by dragging their right edge.
//
// Selection (in the focused column): a click or an arrow selects one entry; Shift+click and
// Shift+arrows/Page/Home/End select a range from the anchor; Ctrl+click adds or removes one
// entry; Ctrl+arrows move the cursor alone and Ctrl+Space adds or removes the entry under it;
// Ctrl+A selects everything, Escape goes back to the cursor's entry. With more than one entry
// selected no column opens after it: the info pane sums the selection up.
//
// Scrolling: each column scrolls vertically (wheel glide, touchpad with inertia); the row of
// columns scrolls horizontally (touchpad, tilt wheel, Shift+wheel) and glides by itself to keep
// the focused column and the one it opens in view. A touchpad gesture is locked to the axis it
// starts on.
//
// The grid can take over the focused column's folder (focused_folder(), then suspend()) and hand
// a folder back (show()), so the cursor and the selection survive the switch.
//
// Loop thread only. Must not outlive the loop, pool or watcher.
class ColumnView {
public:
    using Clock = ui::Scroller::Clock;

    static constexpr float kDefaultColumnWidth = 260.0F;
    static constexpr float kMinColumnWidth = 140.0F;
    static constexpr float kMaxColumnWidth = 800.0F;
    static constexpr float kInfoWidth = InfoPane::kWidth;

    ColumnView(core::EventLoop& loop, core::WorkerPool& pool, fs::DirectoryWatcher& watcher,
               std::shared_ptr<const fs::MimeDatabase> mime, std::function<void()> redraw,
               std::function<void(ui::CursorShape)> set_cursor, InfoPane* info_pane = nullptr);

    ~ColumnView();

    ColumnView(const ColumnView&) = delete;
    ColumnView& operator=(const ColumnView&) = delete;
    ColumnView(ColumnView&&) = delete;
    ColumnView& operator=(ColumnView&&) = delete;

    // One column showing directory, focused, no cursor.
    void open(const std::filesystem::path& directory);

    // Columns from root down to target, with the cursor on each step of the way (they unfold
    // as each folder loads). target must be inside root.
    void reveal(const std::filesystem::path& root, const std::filesystem::path& target);

    // Focuses the column showing directory, if one does (true then), and goes back there: the
    // folder under its cursor shows again without a cursor, the columns after it close.
    bool focus_folder(const std::filesystem::path& directory);

    // A drag rests on the entry called name in directory's column: that folder opens beside it and
    // takes the focus. The columns it closes are put away as they are, until keep_opened() lets
    // go of them or undo_opened() brings them back, with the selections, the focus and the scroll
    // positions there were before the first open_beside().
    void open_beside(const std::filesystem::path& directory, const std::string& name);

    void keep_opened() { aside_.reset(); }

    void undo_opened();

    // Dotfiles listed in every column, or left out (hidden at first). Left out, the columns
    // before the focused one keep the hidden entry that leads on, the others move their cursor.
    void set_show_hidden(bool show);

    // Only what a file chooser's filter passes, in every folder shown (empty: everything).
    void set_only(fs::Listing::Only only);

    // The order of every folder the columns show, now and later (the window's: Browser::set_sort).
    void set_order(const fs::SortOrder& order);

    // The rows' size (ListSize, kListSizes[index]), as the window sets it: no zoom handler call.
    void set_list_size(std::size_t index);

    [[nodiscard]] std::size_t list_size() const noexcept { return list_size_; }

    // Ctrl+plus/minus/0 and Ctrl+wheel changed the size: the window makes it every list's.
    void set_zoom_handler(std::function<void(std::size_t)> zoomed) { zoomed_ = std::move(zoomed); }

    // The folder of the focused column; nullptr before open().
    [[nodiscard]] std::shared_ptr<Folder> focused_folder() const;

    // Another view shows the folders for now: changes to their selections wait for show().
    void suspend() noexcept { suspended_ = true; }

    // Back on screen, with folder in the focused column: the column that holds it, or columns
    // from the deepest one that leads to it (its parent's, when none does), down to folder
    // itself, with its cursor and selection as they are.
    void show(std::shared_ptr<Folder> folder);

    // Lays out and draws into bounds at time now (advancing every animation).
    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    // An animation is running: the window should keep drawing frames.
    [[nodiscard]] bool animating() const noexcept;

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

    // Where a drag over the window would drop (the browser's).
    void set_drop_mark(const DropMark* drop) { drop_ = drop; }

    void set_info_pane(InfoPane* info_pane) noexcept { info_pane_ = info_pane; }

    void set_folder_release_handler(std::function<void(std::size_t)> handler) {
        folder_release_ = std::move(handler);
    }

    void set_folder_load_handler(std::function<void(std::shared_ptr<Folder>)> handler) {
        folder_load_ = std::move(handler);
    }

    void set_mount_table(std::filesystem::path path) { mount_table_ = std::move(path); }

    // The column and row at a window point, as last drawn; nullopt off the columns (a divider,
    // the info pane, outside).
    [[nodiscard]] std::optional<ViewHit> hit(float x, float y) const;

    // A rubber band over folder's entries: where it runs (nullopt when folder is not shown),
    // the entries a band in content points touches, and scrolling under it by pixels.
    [[nodiscard]] std::optional<BandLane> band_lane(const Folder& folder) const;
    [[nodiscard]] std::vector<std::size_t> band_entries(const Folder& folder,
                                                        const ui::Rect& content) const;
    void band_scroll(const Folder& folder, float pixels);

    [[nodiscard]] std::size_t column_count() const noexcept { return columns_.size(); }

    [[nodiscard]] Column& column(std::size_t index) { return *columns_.at(index).column; }

    [[nodiscard]] const Column& column(std::size_t index) const {
        return *columns_.at(index).column;
    }

    [[nodiscard]] std::size_t focus() const noexcept { return focus_; }

    // reveal() or show() is still unfolding the columns: the focused one is not the last word.
    [[nodiscard]] bool revealing() const noexcept { return !reveal_.empty(); }

    // Every column has loaded (snapshots, tests).
    [[nodiscard]] bool loading() const;

    [[nodiscard]] float scroll_offset() const noexcept { return scroller_.offset(); }

private:
    void zoom(std::size_t index);
    void right_click(float x, float y);

    struct Slot {
        std::unique_ptr<Column> column;
        float width{kDefaultColumnWidth};
        float x{0.0F};  // left edge in content coordinates, set by layout()
    };

    struct Aside {
        struct Chosen {
            std::shared_ptr<Folder> folder;
            std::vector<std::string> selected;
            std::string cursor;
            float offset{0.0F};
        };

        std::size_t live{0};  // columns of before still shown
        std::vector<Slot> closed;
        std::vector<Chosen> chosen;  // of each folder a cursor was moved in, in that order
        std::size_t focus{0};
        float offset{0.0F};
    };

    enum class Axis : std::uint8_t { none, vertical, horizontal };

    std::shared_ptr<Folder> make_folder(const std::filesystem::path& directory);
    std::unique_ptr<Column> make_column(const std::filesystem::path& directory);
    std::unique_ptr<Column> make_column(std::shared_ptr<Folder> folder);
    void open(std::shared_ptr<Folder> folder);
    void on_cursor_changed(const Folder* folder);
    void sync_after(std::size_t index);
    void truncate(std::size_t count);
    void go_left();
    void go_right();
    void focus_on(std::size_t index);
    void layout();
    [[nodiscard]] bool shows_info() const;
    [[nodiscard]] float content_width() const;
    [[nodiscard]] std::optional<std::size_t> column_at(float x) const;
    [[nodiscard]] std::optional<std::size_t> divider_at(float x, float y) const;
    void scroll(const ui::PointerEvent& event, Clock::time_point now);
    void update_hover();
    // The scrollbars (the strip's, then the column's under the pointer): a left press taken,
    // a drag followed, a drag ended; each returns true when it was a scrollbar's.
    bool press_bar(float x, float y, Clock::time_point now);
    bool drag_bar(float x, float y);
    bool release_bar();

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
    const DropMark* drop_{nullptr};
    std::function<void(ui::CursorShape)> set_cursor_;
    InfoPane* info_pane_;
    std::filesystem::path mount_table_{"/proc/self/mountinfo"};
    ui::Rect info_area_{};  // where the info pane was last drawn; empty when not shown

    std::vector<Slot> columns_;
    std::optional<Aside> aside_;
    std::size_t focus_{0};
    std::filesystem::path reveal_;   // where reveal() is heading; empty when done
    std::shared_ptr<Folder> adopt_;  // the folder show() unfolds to, used as its column
    bool suspended_{false};
    bool show_hidden_{false};
    fs::Listing::Only only_;
    fs::SortOrder order_;
    std::size_t list_size_{kUsualListSize};
    float zoom_wheel_{0.0F};  // Ctrl+wheel notches not yet turned into a step
    std::function<void(std::size_t)> zoomed_;
    ui::Scroller scroller_;  // horizontal
    ScrollBar scroll_bar_{ScrollBar::Axis::horizontal};
    std::optional<std::size_t> bar_column_;  // the column whose scrollbar is dragged
    bool reveal_focus_{false};               // glide to show the focused column at the next draw
    float shift_{0.0F};  // added to the offset at the next draw (a column prepended)

    ui::Rect area_{};  // where the columns were last drawn
    float pointer_x_{0.0F};
    float pointer_y_{0.0F};
    bool pointer_inside_{false};
    std::optional<std::size_t> hovered_column_;
    std::optional<std::size_t> resizing_;  // column whose right edge is being dragged
    float resize_grab_{0.0F};              // pointer x minus the edge when the drag began
    bool over_divider_{false};
    Axis gesture_axis_{Axis::none};  // touchpad gesture lock
    std::optional<std::size_t> gesture_column_;
    // False once destroyed: folders that left columns_ earlier must not call back into a gone view.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::views
