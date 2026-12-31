#pragma once

#include <atomic>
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
#include "nordend/fs/checksum.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/probe_lanes.hpp"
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
// One file's SHA-256 is added up only when asked for ("Calculate"), and stops when the pane shows
// something else, or nothing.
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
    // How long the previous file stays shown while the next one's summary and thumbnail load.
    static constexpr std::chrono::milliseconds kHoldDelay{100};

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

    // A click at (x, y): true when the pane took it ("More details", the SHA-256's links; on the
    // sum itself, it selects it).
    bool click(float x, float y);

    // A wheel or touchpad scroll: true when it was over the pane, which scrolls when its content
    // is taller than it.
    bool scroll(const ui::PointerEvent& event, Clock::time_point now);

    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    [[nodiscard]] bool expanded() const noexcept { return expanded_; }

    // "More details" or a link of the SHA-256's is there, as last drawn.
    [[nodiscard]] bool clickable_at(float x, float y) const {
        return toggle_.contains(x, y) || sum_link_.contains(x, y);
    }

    // Before a frame: what it drew is gone unless it is drawn again (a view without the pane).
    void forget_layout() noexcept {
        toggle_ = sum_link_ = sum_text_ = {};
        sum_shown_ = false;
        drawn_ = false;
    }

    // After the frame: a sum whose file it did not show stops.
    void end_frame();

    // folder's selection is one regular file on a disk, whose SHA-256 can be added up.
    [[nodiscard]] static bool can_sum(const Folder& folder);
    // Starts adding up the SHA-256 of that file, unless it is under way or known.
    void start_sum(const Folder& folder);
    // Stops it, or lets go of the one known.
    void forget_sum();
    // The same if its file is on the disk mounted there, before that is unmounted. True when it was
    // being read.
    bool forget_sum_in(const std::filesystem::path& mount_point);

    // "Copy" beside the sum was clicked.
    void set_copy_sum_handler(std::function<void(const std::string& sum)> copy) {
        copy_sum_ = std::move(copy);
    }

    // The sum, while it is selected; else empty.
    [[nodiscard]] std::string selected_sum() const {
        return sum_ && sum_->selected ? sum_->result.sha256 : std::string{};
    }

    void deselect_sum();

    // The sum's outcome; nullptr while there is none (tests).
    [[nodiscard]] const fs::Checksum* sum() const noexcept {
        return sum_ && !sum_->running ? &sum_->result : nullptr;
    }

    // Whether the file is open and being read for the sum (tests).
    [[nodiscard]] bool sum_reading() const noexcept {
        return sum_ && sum_->running && *sum_->read > 0;
    }

    // "Calculate", "Cancel" or "Copy", and the sum's digits, as last drawn (tests).
    [[nodiscard]] const ui::Rect& sum_link_rect() const noexcept { return sum_link_; }

    [[nodiscard]] const ui::Rect& sum_text_rect() const noexcept { return sum_text_; }

    // The width the user gave it (dragging its edge in the grid or the details).
    [[nodiscard]] float width() const noexcept { return width_; }

    // Clamped to [kMinWidth, kMaxWidth].
    void set_width(float width);

    // Its width in a view this wide: narrowed to leave the view kMinContent, 0 when even
    // kMinWidth does not fit.
    [[nodiscard]] float width_in(float view_width) const;

    void set_expanded(bool expanded);

    // While true (Quick Look is open), reuses already-loaded textures via peek() without starting
    // thumbnail requests.
    void set_thumbnails_paused(bool paused) noexcept { thumbnails_paused_ = paused; }

    [[nodiscard]] bool thumbnails_paused() const noexcept { return thumbnails_paused_; }

    // What it shows is still being read, a folder's size included (snapshots, tests).
    [[nodiscard]] bool loading() const noexcept;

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

    // No summary or sum, and none being read: inside an archive, and before a share is
    // disconnected.
    void forget_summary();

private:
    // Reads path's summary unless it is the one shown or on its way (types: an archive's).
    void request(const std::filesystem::path& path, std::int64_t modified_ns, std::string mime,
                 preview::Kind kind, std::shared_ptr<const fs::MimeDatabase> types);

    // Adds up the size of roots (one folder, or the entries selected) after kMeasureDelay unless
    // key names what is measured already; no roots stops measuring.
    void measure(std::vector<std::filesystem::path> roots, std::string key);

    // The "Size" row of a folder: what is known so far.
    [[nodiscard]] static std::string size_text_of(const std::optional<fs::Tally>& size, bool done);

    [[nodiscard]] std::string size_text() const { return size_text_of(size_, size_done_); }

    void clear_hold();
    void clear_summary();

    // A copy of the entry (or folder itself) last drawn, kept so a selection change does not flash
    // empty.
    struct Snapshot {
        const void* folder_id{nullptr};
        std::filesystem::path folder;
        std::filesystem::path path;
        bool folder_only{false};
        std::size_t folder_items{0};
        std::string name;
        fs::Entry entry;
        std::string mime_name;
        std::string icon_name;
        preview::Kind kind{preview::Kind::info};
        bool wants_thumbnail{false};
        bool wants_video_thumbnail{false};
        bool shows_hidden{false};
        std::optional<std::uint64_t> packed_size;
        bool type_runs{false};
        bool runs_as_program{false};
        std::string original_location;
        std::string deleted;
        bool can_sum{false};
        std::shared_ptr<const preview::Summary> summary;
        std::optional<fs::Tally> size;
        bool size_done{false};
    };

    struct ThumbKey {
        std::filesystem::path path;
        std::int64_t modified_ns{0};
        thumbs::Size size{thumbs::Size::normal};
    };

    // The SHA-256 asked for: of which file, as listed then.
    struct Sum {
        std::filesystem::path path;
        std::uint64_t size{0};
        std::int64_t modified_ns{0};
        bool running{true};
        bool selected{false};
        std::shared_ptr<std::atomic<std::uint64_t>> read;
        std::uint64_t percent{0};  // as last drawn
        core::CancelToken token;
        core::EventLoop::SourceId timer{0};  // redraws the progress
        fs::Checksum result;
    };

    struct Writer;

    void start_sum(std::filesystem::path path, const fs::Entry& entry);
    void sum_done(fs::Checksum result);
    void draw_sum(Writer& out, const theme::Palette& palette, const std::filesystem::path& path,
                  const fs::Entry& entry);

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
    std::optional<Sum> sum_;
    // A thread of its own, only while a sum is read: a file takes as long as it takes, and one on
    // a dead share must not hold a worker or the window.
    std::unique_ptr<fs::ProbeLanes> sum_thread_;
    std::function<void(const std::string&)> copy_sum_;
    std::filesystem::path sum_path_;  // the file "Calculate" is for, as last drawn
    fs::Entry sum_entry_;
    bool sum_shown_{false};
    ui::Rect sum_link_{};
    ui::Rect sum_text_{};
    bool expanded_{false};
    float width_{kWidth};
    ui::Rect bounds_{};  // as last drawn
    ui::Rect toggle_{};  // "More details", as last drawn; empty when not shown
    std::string shown_name_;
    std::string shown_icon_;
    std::optional<Snapshot> last_shown_;
    std::optional<Clock::time_point> hold_since_;
    core::EventLoop::SourceId hold_timer_{0};
    std::optional<ThumbKey> hold_thumb_;
    bool thumbnails_paused_{false};
    bool drawn_{true};
    ui::Scroller scroller_;
    float content_height_{0.0F};  // of the last draw
    // False once destroyed: results still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::views
