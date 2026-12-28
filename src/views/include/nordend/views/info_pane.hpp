#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/thumbnails.hpp"

namespace nordend::views {

// The info pane: a preview of what is selected in a folder and what it is. The same in every view
// (the columns draw it after their last column, the grid and the details at their right), so one
// object serves them all and keeps what it read.
//
// From top to bottom, centered: the preview (a photo's thumbnail, a text file's first lines, else
// the icon), the name and type, then sections: information (size, pixels, dates), the shot (camera,
// lens, exposure, the darktable rating) for photos, and on request ("More details") permissions,
// owner, location and the rest of the exposure. Several entries selected: how many and how big;
// nothing selected: the folder itself. What the directory entry says shows at once, the rest when
// read on a worker. A folder's size (or a selection's with folders in it) is added up on a
// worker too, once the cursor rests (kMeasureDelay), showing the sum as it grows; moving on
// cancels it.
//
// Loop thread only. Draw it while drawing (thumbnail textures are made then).
class InfoPane {
public:
    using Clock = ui::Scroller::Clock;

    static constexpr float kWidth = 300.0F;  // at start, and after a double click on its edge
    static constexpr float kMinWidth = 240.0F;
    static constexpr float kMaxWidth = 720.0F;
    // A view keeps at least this for its content: the pane narrows, then is left out.
    static constexpr float kMinContent = 320.0F;
    // Either side of the pane's edge, where the pointer grabs it (grid and details).
    static constexpr float kEdgeGrab = 4.0F;

    // How long the cursor rests on a folder before its size is added up: walking past folders
    // with the arrows starts nothing.
    static constexpr std::chrono::milliseconds kMeasureDelay{250};

    // thumbnails may be nullptr: icons only.
    InfoPane(core::EventLoop& loop, core::WorkerPool& pool, Thumbnails* thumbnails,
             std::function<void()> redraw);
    ~InfoPane();

    InfoPane(const InfoPane&) = delete;
    InfoPane& operator=(const InfoPane&) = delete;
    InfoPane(InfoPane&&) = delete;
    InfoPane& operator=(InfoPane&&) = delete;

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, const Folder& folder, Clock::time_point now);

    // A click at (x, y): true when the pane took it ("More details").
    bool click(float x, float y);

    // A wheel or touchpad scroll: true when it was over the pane, which scrolls when its content
    // is taller than it.
    bool scroll(const ui::PointerEvent& event, Clock::time_point now);

    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    [[nodiscard]] bool expanded() const noexcept { return expanded_; }

    // "More details" is there, as last drawn.
    [[nodiscard]] bool clickable_at(float x, float y) const { return toggle_.contains(x, y); }

    // Before a frame: what it drew is gone unless it is drawn again (a view without the pane).
    void forget_layout() noexcept { toggle_ = {}; }

    // The width the user gave it (dragging its edge in the grid or the details).
    [[nodiscard]] float width() const noexcept { return width_; }

    // Clamped to [kMinWidth, kMaxWidth].
    void set_width(float width);

    // Its width in a view this wide: narrowed to leave the view kMinContent, 0 when even
    // kMinWidth does not fit.
    [[nodiscard]] float width_in(float view_width) const;

    void set_expanded(bool expanded);

    // What it shows is still being read, a folder's size included (snapshots, tests).
    [[nodiscard]] bool loading() const noexcept {
        return job_.has_value() || size_timer_ != 0 || size_job_.has_value();
    }

    // What was read about the entry shown last; nullptr before it arrives (tests).
    [[nodiscard]] const preview::Summary* summary() const noexcept { return summary_.get(); }

    // The folder's size as added up so far; nullopt before it starts (tests).
    [[nodiscard]] const std::optional<fs::Tally>& folder_size() const noexcept { return size_; }

    // The folder's size is all added up (tests).
    [[nodiscard]] bool folder_size_done() const noexcept { return size_done_; }

    // Heading, icon and details toggle from the last draw (tests).
    [[nodiscard]] const std::string& shown_name() const noexcept { return shown_name_; }

    [[nodiscard]] const std::string& shown_icon() const noexcept { return shown_icon_; }

    [[nodiscard]] bool has_toggle() const noexcept { return toggle_.width > 0.0F; }

    // No summary, and none being read: inside an archive, and before a share is disconnected.
    void forget_summary();

private:
    // Reads path's summary unless it is the one shown or on its way (types: an archive's).
    void request(const std::filesystem::path& path, std::int64_t modified_ns, std::string mime,
                 preview::Kind kind, std::shared_ptr<const fs::MimeDatabase> types);

    // Adds up the size of roots (one folder, or the entries selected) after kMeasureDelay unless
    // key names what is measured already; no roots stops measuring.
    void measure(std::vector<std::filesystem::path> roots, std::string key);

    // The "Size" row of a folder: what is known so far.
    [[nodiscard]] std::string size_text() const;

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    Thumbnails* thumbnails_;
    std::function<void()> redraw_;

    std::string key_;  // what summary_ is (or will be) about
    std::optional<core::CancelToken> job_;
    std::shared_ptr<const preview::Summary> summary_;
    std::string size_key_;  // what size_ is (or will be) about
    core::EventLoop::SourceId size_timer_{0};
    std::optional<core::CancelToken> size_job_;
    std::optional<fs::Tally> size_;  // so far
    bool size_done_{false};
    bool expanded_{false};
    float width_{kWidth};
    ui::Rect bounds_{};  // as last drawn
    ui::Rect toggle_{};  // "More details", as last drawn; empty when not shown
    std::string shown_name_;
    std::string shown_icon_;
    ui::Scroller scroller_;
    float content_height_{0.0F};  // of the last draw
    // False once destroyed: results still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::views
