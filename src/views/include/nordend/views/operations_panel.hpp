#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "nordend/fs/transfer_queue.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/scroll_bar.hpp"

namespace nordend::views {

struct ActiveOperation {
    fs::TransferId id{0};
    std::string title;
    std::string detail;
    float fraction{-1.0F};  // 0 to 1; negative when not known yet
    bool paused{false};
};

struct QueuedOperation {
    fs::TransferId id{0};
    std::string title;
};

struct FinishedOperation {
    std::string title;
    std::string status;
    bool error{false};
    std::uint64_t retry_id{0};
    std::size_t retry_count{0};
};

struct OperationsSnapshot {
    std::optional<ActiveOperation> active;
    std::vector<QueuedOperation> queued;
    std::vector<FinishedOperation> recent;
};

// A card over the window showing the active transfer, the queued ones and recent finished
// operations of this session, with pause/resume, per-job cancel and clear.
//
// Loop thread only.
class OperationsPanel {
public:
    using Clock = ui::Scroller::Clock;

    static constexpr float kArrowStep = 56.0F;

    struct Callbacks {
        std::function<void()> redraw;
        std::function<void()> toggle_pause;
        std::function<void(fs::TransferId id)> cancel;
        std::function<void()> clear_recent;
        std::function<void(std::uint64_t id)> retry{};  // NOLINT(readability-redundant-member-init)
    };

    explicit OperationsPanel(Callbacks callbacks);

    void open();
    void close();
    void toggle();

    [[nodiscard]] bool is_open() const noexcept { return open_; }

    void set_snapshot(OperationsSnapshot snapshot);

    [[nodiscard]] const OperationsSnapshot& snapshot() const noexcept { return snapshot_; }

    [[nodiscard]] bool animating() const noexcept { return open_ && scroller_.animating(); }

    [[nodiscard]] bool clickable_at(float x, float y) const;

    // Takes every pointer event while open; a left click outside the card closes it.
    void pointer(const ui::PointerEvent& event, Clock::time_point now);

    // Every key while open: Escape closes, Space/P toggles pause on the active job, arrows scroll.
    bool key(const ui::KeyEvent& event, Clock::time_point now);

    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, Clock::time_point now);

    [[nodiscard]] const ui::Rect& card_area() const noexcept { return card_; }

    [[nodiscard]] const ui::Rect& list_area() const noexcept { return list_; }

private:
    enum class Action : std::uint8_t { close, toggle_pause, cancel, clear_recent, retry };

    struct HitButton {
        ui::Rect rect;
        Action action{Action::close};
        fs::TransferId id{0};
    };

    [[nodiscard]] std::optional<std::size_t> button_at(float x, float y) const;
    void activate(const HitButton& button);

    Callbacks callbacks_;
    OperationsSnapshot snapshot_;
    bool open_{false};
    ui::Scroller scroller_;
    ScrollBar scroll_bar_{ScrollBar::Axis::vertical, 8.0F};
    ui::Rect card_{};
    ui::Rect list_{};
    std::vector<HitButton> buttons_;
    std::optional<std::size_t> hovered_;
};

}  // namespace nordend::views
