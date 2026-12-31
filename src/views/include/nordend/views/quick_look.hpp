#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/texture.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/scroll_bar.hpp"
#include "nordend/views/text_selection.hpp"
#include "nordend/views/thumbnails.hpp"

namespace nordend::views {

class MarkdownView;

// Quick Look: an overlay showing the entry under a folder's cursor, large. It follows the
// cursor: the view underneath keeps the keys, so arrows walk the folder and Quick Look shows
// where they land. What it shows comes from preview::provider_for: images and camera raw files
// fitted to the window, first from their thumbnail (at once) then sharp; text files on a page
// that scrolls with the wheel or the touchpad; an information card for the rest. The entries
// before and after are prepared in advance.
//
// Loop thread only. Textures are created while drawing.
class QuickLook {
public:
    using Clock = ui::Scroller::Clock;
    using NowFn = std::function<Clock::time_point()>;

    static constexpr float kTextLineHeight = 20.0F;  // a text page's line, logical pixels
    static constexpr std::chrono::milliseconds kNoticeTime{2500};
    static constexpr std::chrono::milliseconds kHoldLimit{150};
    static constexpr std::chrono::milliseconds kSettleDelay{120};
    static constexpr std::chrono::milliseconds kResizeDebounce{200};
    static constexpr float kDownscaleReloadThreshold = 0.5F;
    static constexpr std::size_t kRetainedBudgetBytes = std::size_t{256} << 20;
    static constexpr std::size_t kMaxRetainedPhotos = 8;

    enum class ImageStage : std::uint8_t {
        own,
        peek,
        held,
        blank,
        fallback,
    };

    // thumbnails and prepared may be nullptr (no blurry stage / no shared GPU thumbnails).
    QuickLook(core::EventLoop& loop, core::WorkerPool& pool,
              std::shared_ptr<const fs::MimeDatabase> mime,
              std::shared_ptr<const thumbs::Cache> thumbnails, std::function<void()> redraw,
              Thumbnails* prepared = nullptr);
    ~QuickLook();

    QuickLook(const QuickLook&) = delete;
    QuickLook& operator=(const QuickLook&) = delete;
    QuickLook(QuickLook&&) = delete;
    QuickLook& operator=(QuickLook&&) = delete;

    // Opens on folder's cursor entry; does nothing when there is none.
    void open(std::shared_ptr<Folder> folder, Clock::time_point now);
    void close();

    // Called once when close() transitions from open to closed, after slots are dropped.
    void set_close_handler(std::function<void()> on_close) { on_close_ = std::move(on_close); }

    // After a GL context reset: forgets all GPU textures without glDeleteTextures and re-queues
    // any image/video preview whose CPU pixels were already released.
    void on_context_lost();

    void show_notice(std::string text, bool error = false,
                     std::chrono::milliseconds time = kNoticeTime);

    [[nodiscard]] const std::string& notice() const noexcept { return notice_; }

    [[nodiscard]] bool notice_error() const noexcept { return notice_error_; }

    [[nodiscard]] bool notice_pending() const noexcept { return notice_timer_ != 0; }

    [[nodiscard]] bool hold_pending() const noexcept { return hold_timer_ != 0; }

    [[nodiscard]] bool settle_pending() const noexcept { return settle_timer_ != 0; }

    [[nodiscard]] bool resize_pending() const noexcept { return resize_timer_ != 0; }

    // Overrides resize debounce timing for tests.
    void set_resize_debounce(std::chrono::milliseconds delay) noexcept;
    void set_resize_clock(NowFn now);

    // Overrides the retained-photo memory budget for tests.
    void set_retained_budget(std::size_t bytes) noexcept { retained_budget_ = bytes; }

    [[nodiscard]] bool is_open() const noexcept { return folder_ != nullptr; }

    // Shows what folder's cursor is on now (it may have moved, or the view may show another
    // folder); closes when it is on nothing.
    void follow(std::shared_ptr<Folder> folder, Clock::time_point now = Clock::now());

    // Wheel and touchpad scroll a text page; on it, the left button selects text (drag, double
    // click a word, triple click a line, Shift+click to extend). True when a press was taken
    // (on the page); the owner does what it wants with the others (a click elsewhere closes).
    bool pointer(const ui::PointerEvent& event, Clock::time_point now);

    // On a text page: Home and End go to its top and bottom, Page Up and Page Down a page up
    // and down. False for other keys, or when no text page is shown.
    bool text_key(const ui::KeyEvent& event, Clock::time_point now);

    // The compositor showed the last frame drawn (its frame callback): the debug log says when a
    // sharp image reached the screen.
    void frame_shown(Clock::time_point now);

    // A text page is shown (Ctrl+A and Ctrl+C are then its own; false for rendered Markdown).
    [[nodiscard]] bool shows_text() const {
        return shown_text() != nullptr && !showing_markdown_preview();
    }

    // Whether the shown entry has a rendered Markdown preview (Preview / Source toggle).
    [[nodiscard]] bool has_markdown() const;
    [[nodiscard]] bool showing_markdown_preview() const;
    bool toggle_markdown_source();
    void set_markdown_source(bool source);

    [[nodiscard]] ui::Rect preview_button_rect() const noexcept { return preview_btn_; }

    [[nodiscard]] ui::Rect source_button_rect() const noexcept { return source_btn_; }

    // Selects the whole text shown.
    void select_all_text();

    // The text selected; empty when nothing is.
    [[nodiscard]] std::string selected_text() const;

    // The selection on the text page (tests).
    [[nodiscard]] const TextSelection& text_selection() const noexcept { return selection_; }

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    // The fade-in or a text page's scrolling is running.
    [[nodiscard]] bool animating(Clock::time_point now) const;

    // The shown entry's content is still being made (snapshots, tests).
    [[nodiscard]] bool loading() const;

    // The shown entry's content once made; nullptr before (tests). A picture's pixels are
    // premultiplied, ready for the GPU.
    [[nodiscard]] const preview::Content* content() const;

    // The name of the entry shown; empty when closed.
    [[nodiscard]] const std::string& shown() const noexcept { return shown_name_; }

    // The shown text page's scrolling (the snapshot tool's benchmark), and sideways.
    [[nodiscard]] ui::Scroller& text_scroller() noexcept { return text_scroller_; }

    [[nodiscard]] ui::Scroller& text_sideways() noexcept { return text_sideways_; }

    // Fitted rectangle for a sharp image (never larger than its own pixels).
    [[nodiscard]] static ui::Rect sharp_image_rect(const ui::Rect& area, std::uint32_t image_width,
                                                   std::uint32_t image_height,
                                                   float scale) noexcept;

    // True when sharp_image_rect() would draw the image below kDownscaleReloadThreshold physical
    // scale on either axis (sharp textures have no mipmaps, so >2x downscaling aliases).
    [[nodiscard]] static bool needs_downscale_reload(const ui::Rect& area,
                                                     std::uint32_t image_width,
                                                     std::uint32_t image_height,
                                                     float scale) noexcept;

    // Fitted rectangle for a cached video thumbnail (at most 2x its own pixels in physical
    // pixels).
    [[nodiscard]] static ui::Rect video_thumbnail_rect(const ui::Rect& area,
                                                       std::uint32_t thumb_width,
                                                       std::uint32_t thumb_height,
                                                       float scale) noexcept;

    // Fitted rectangle for a thumbnail so it lands at the sharp image's size when shown or
    // original dimensions are known (or the thumbnail itself is smaller than thumb_side); a
    // full-size thumbnail without dimensions fills area, as before.
    [[nodiscard]] static ui::Rect thumbnail_image_rect(
        const ui::Rect& area, std::uint32_t thumb_width, std::uint32_t thumb_height,
        std::uint32_t full_width, std::uint32_t full_height, float scale,
        std::uint32_t thumb_side = 256, std::uint32_t shown_width = 0,
        std::uint32_t shown_height = 0) noexcept;

    // Whether a thumbnail's final display size is known (from shown/full dimensions, or because
    // the thumbnail itself is smaller than thumb_side in both dimensions). Uncertain thumbnails
    // would stretch to fill the area, so Quick Look waits kHoldLimit before showing them.
    [[nodiscard]] static bool thumbnail_size_known(
        std::uint32_t thumb_width, std::uint32_t thumb_height, std::uint32_t full_width,
        std::uint32_t full_height, std::uint32_t shown_width, std::uint32_t shown_height,
        std::uint32_t thumb_side = 256) noexcept;

    [[nodiscard]] static ImageStage image_stage(
        bool has_own_texture, bool has_peek, bool coming, bool has_held, Clock::duration held_for,
        bool has_uncertain_own = false, bool has_uncertain_peek = false,
        Clock::duration shown_for = Clock::duration::zero()) noexcept;

    // Size of the sharp image of the shown entry once made (tests).
    [[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>> image_size() const;

    // Sharp GPU texture of the shown entry once uploaded; nullptr otherwise (tests).
    [[nodiscard]] const ui::Texture* image_texture() const noexcept;

    // Thumbnail GPU texture of the shown entry while shown; nullptr otherwise (tests).
    [[nodiscard]] const ui::Texture* thumbnail_texture() const noexcept;

    // What it holds (the memory report): slots, GPU texture bytes, pixel bytes kept in memory.
    struct Usage {
        std::size_t slots{0};
        std::size_t texture_bytes{0};
        std::size_t pixel_bytes{0};
    };

    [[nodiscard]] Usage usage() const;

private:
    struct Slot {
        std::filesystem::path path;
        preview::Kind kind{preview::Kind::info};
        bool cached_video{false};
        std::uint64_t last_shown{0};
        std::optional<core::CancelToken> thumbnail_job;
        std::optional<core::CancelToken> content_job;
        std::uint64_t content_generation{0};
        std::uint32_t requested_width{0};
        std::uint32_t requested_height{0};
        std::shared_ptr<picture::Image> thumbnail_pixels;
        thumbs::Size thumbnail_size{thumbs::Size::large};
        std::uint32_t thumbnail_full_width{0};
        std::uint32_t thumbnail_full_height{0};
        std::uint32_t thumbnail_shown_width{0};
        std::uint32_t thumbnail_shown_height{0};
        bool thumbnail_done{false};
        std::shared_ptr<preview::Content> content;  // once made (for images, the sharp stage)
        std::unique_ptr<ui::Texture> thumbnail_texture;
        std::unique_ptr<ui::Texture> image_texture;
        bool image_upload_failed{false};
        bool replace_image_texture{false};
        bool resize_job_active{false};
        // When the content was asked for, and whether as the entry shown or a neighbour made in
        // advance: the debug log says how long it took (ROADMAP 7.6).
        Clock::time_point requested;
        bool in_advance{false};
        bool thumbnail_logged{false};
        // Where an image's time went, for the debug line written once it is on screen: its job
        // started and finished on a worker, reached the loop thread, was uploaded (how long),
        // was drawn; then the compositor's next frame callback.
        Clock::time_point started;
        Clock::time_point made;
        Clock::time_point delivered;
        Clock::time_point drawn;
        double upload_ms{0.0};
        bool shown_logged{true};  // false between the image's first draw and its frame shown
    };

    struct HeldImage {
        std::string slot_key;
        std::unique_ptr<ui::Texture> texture;
        bool thumbnail{false};
        bool video{false};
        thumbs::Size thumbnail_size{thumbs::Size::large};
        std::uint32_t full_width{0};
        std::uint32_t full_height{0};
        std::uint32_t shown_width{0};
        std::uint32_t shown_height{0};
        Clock::time_point since;
        bool holding{false};
    };

    struct PictureStageInput {
        const ui::Texture* own{nullptr};
        bool own_is_thumbnail{false};
        bool video{false};
        bool has_certain_own{false};
        bool has_uncertain_own{false};
        bool coming{false};
        thumbs::Size thumbnail_size{thumbs::Size::large};
        std::uint32_t full_width{0};
        std::uint32_t full_height{0};
        std::uint32_t shown_width{0};
        std::uint32_t shown_height{0};
    };

    [[nodiscard]] const preview::Provider& provider_of(const fs::Entry& entry) const;
    [[nodiscard]] bool is_cached_video(const fs::Entry& entry) const;
    [[nodiscard]] std::string key_of(const fs::Entry& entry) const;
    [[nodiscard]] const preview::Text* shown_text() const;
    [[nodiscard]] const ui::Texture* held_texture() const;
    [[nodiscard]] Thumbnails::Ready peek_thumbnail(const fs::Entry& entry) const;
    void arm_hold_timer(std::chrono::milliseconds delay = kHoldLimit);
    void release_held();
    void arm_settle_timer(std::string key);
    void cancel_settle_timer();

    [[nodiscard]] bool settling() const noexcept {
        return settle_timer_ != 0 && settle_key_ == shown_key_;
    }

    void submit_content(const std::string& key, Slot& slot, const fs::Entry& entry, bool current,
                        bool keep_existing);
    void ensure_neighbours();
    [[nodiscard]] static bool has_ready_sharp_image(const Slot& slot) noexcept;
    [[nodiscard]] static std::size_t slot_bytes(const Slot& slot) noexcept;
    [[nodiscard]] std::unordered_set<std::string> active_keys() const;
    void trim_retained(const std::unordered_set<std::string>& keep);
    void clear_slots();
    [[nodiscard]] bool can_reload_for_resize(const Slot& slot, const ui::Rect& area,
                                             float scale) const noexcept;
    void note_resize(const ui::Rect& area, float scale, Slot& slot);
    void arm_resize_timer(std::chrono::milliseconds wait);
    void cancel_resize_timer();
    void on_resize_timer();
    Slot& ensure(const fs::Entry& entry, bool current, bool skip_thumbnail = false,
                 bool defer_content = false);
    void drop(std::string_view key, Slot& slot);
    [[nodiscard]] ui::Rect held_rect(const ui::Rect& area, const ui::Texture& texture,
                                     float scale) const noexcept;
    [[nodiscard]] ImageStage draw_picture_stage(ui::Renderer& renderer, const ui::Rect& area,
                                                const theme::Palette& palette,
                                                const fs::Entry& entry,
                                                const PictureStageInput& input, float fade,
                                                Clock::time_point now);
    void draw_image(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                    ui::IconSet& icons, const fs::Entry& entry, Slot& slot, float fade,
                    Clock::time_point now);
    void draw_video_thumbnail(ui::Renderer& renderer, const ui::Rect& area,
                              const theme::Palette& palette, const fs::Entry& entry, Slot& slot,
                              float fade, Clock::time_point now);
    // The scrollbars widen under the pointer.
    void hover_bars(float x, float y);
    void draw_text(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                   const fs::Entry& entry, const preview::Text& text, float fade,
                   Clock::time_point now);
    void draw_markdown(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                       const fs::Entry& entry, const preview::Text& text, float fade,
                       Clock::time_point now);
    void draw_markdown_bar(ui::Renderer& renderer, const ui::Rect& area,
                           const theme::Palette& palette, const std::string& caption, float fade);
    void update_toggle_hover(float x, float y);
    void draw_card(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                   ui::IconSet& icons, const fs::Entry& entry, const preview::Info* info,
                   float fade);
    // An archive seen from outside: what it holds, and its first entries.
    void draw_archive(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                      ui::IconSet& icons, const fs::Entry& entry, const preview::Archive& archive,
                      float fade);
    // A PDF document's metadata card.
    void draw_pdf(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                  ui::IconSet& icons, const fs::Entry& entry, const preview::Pdf& pdf, float fade);
    void draw_notice(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                     float fade) const;
    void clear_notice();

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    std::shared_ptr<const fs::MimeDatabase> mime_;
    std::shared_ptr<const thumbs::Cache> thumbnails_;
    Thumbnails* prepared_{nullptr};
    std::function<void()> redraw_;
    std::function<void()> on_close_;
    // NORDEND_QUICK_LOOK_NEIGHBOURS=0: neighbours are not made in advance (for measurements).
    bool neighbours_{true};

    std::shared_ptr<Folder> folder_;  // nullptr: closed
    std::string shown_name_;
    std::string shown_key_;
    Clock::time_point opened_;
    Clock::time_point shown_since_;
    std::unordered_map<std::string, Slot> slots_;  // shown, neighbours, and recently shown photos
    std::uint64_t shown_order_{0};
    std::size_t retained_budget_{kRetainedBudgetBytes};
    ui::Scroller text_scroller_;  // the shown text page
    ui::Scroller text_sideways_;  // its long lines, sideways
    ScrollBar text_bar_{ScrollBar::Axis::vertical, 4.0F};
    ScrollBar sideways_bar_{ScrollBar::Axis::horizontal, 4.0F};
    // The widest line of the text it was counted for, in characters.
    const preview::Text* widest_for_{nullptr};
    std::size_t widest_{0};
    std::string bottom_for_;   // the log last opened at its bottom (its key)
    TextSelection selection_;  // on the shown text page

    // The text page as last drawn, for the pointer: the lines' area, where text starts, a
    // character's width; valid once drawn.
    struct TextLayout {
        ui::Rect page;
        ui::Rect lines;
        float text_x{0.0F};
        float text_room{0.0F};  // the text's width on the page (line numbers apart)
        float char_width{0.0F};
        bool valid{false};
    };

    TextLayout layout_;
    bool selecting_{false};  // the left button is down on the page
    float pointer_y_{0.0F};  // while selecting: above or below the lines scrolls
    float pointer_x_{0.0F};
    Clock::time_point autoscrolled_;  // the last frame that scrolled while selecting
    [[nodiscard]] TextPoint point_at(float x, float y, const preview::Text& text) const;
    [[nodiscard]] bool autoscrolling() const;
    // Textures of slots dropped outside a draw: deleted at the next draw, with GL current.
    std::vector<std::unique_ptr<ui::Texture>> retired_;
    HeldImage held_;
    core::EventLoop::SourceId hold_timer_{0};
    core::EventLoop::SourceId settle_timer_{0};
    std::string settle_key_;
    // The size images are made for: the last drawn image area, in physical pixels.
    std::uint32_t target_width_{2560};
    std::uint32_t target_height_{1440};
    // Debounced reload of the current sharp image when the preview area shrinks below 0.5x scale.
    core::EventLoop::SourceId resize_timer_{0};
    std::chrono::milliseconds resize_debounce_{kResizeDebounce};
    NowFn resize_now_{[] { return Clock::now(); }};
    Clock::time_point resize_last_;
    std::string resize_key_;
    ui::Rect resize_area_{};
    float resize_scale_{1.0F};
    std::uint32_t resize_target_width_{0};
    std::uint32_t resize_target_height_{0};
    bool resize_pending_{false};
    std::string notice_;
    bool notice_error_{false};
    core::EventLoop::SourceId notice_timer_{0};
    bool markdown_source_{false};
    ui::Rect preview_btn_;
    ui::Rect source_btn_;
    std::uint8_t hovered_toggle_{0};  // 0: none, 1: preview, 2: source
    std::unique_ptr<MarkdownView> markdown_view_;
    // False once destroyed: results still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::views
