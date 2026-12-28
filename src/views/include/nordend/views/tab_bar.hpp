#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/scroller.hpp"
#include "nordend/ui/seat.hpp"

namespace nordend::views {

// The tabs above the path, shown while there are two or more (ROADMAP 9.1): one per pane, named
// after its folder, the one shown standing out. A click on a tab shows it; its × or a middle click
// closes it; the + at the end opens a new tab. The tabs share the width, each between kMinWidth
// and kMaxWidth. When they do not fit even so, they scroll under the wheel and the touchpad, the
// one shown is brought into view, and the + stays at the right beside a button with their number,
// which lists them all.
//
// Loop thread only.
class TabBar {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr float kHeight = 36.0F;
    static constexpr float kMinWidth = 90.0F;
    static constexpr float kMaxWidth = 240.0F;

    struct Handlers {
        std::function<void(std::size_t)> select;
        std::function<void(std::size_t)> close;
        std::function<void()> add;
        std::function<void(float, float)> list;  // the number: a list of the tabs at this point
    };

    TabBar(std::function<void()> redraw, Handlers handlers);

    // titles: one per tab, in order; active: the one shown; id: its own, wherever it moves;
    // can_add: false dims the +, which still answers a click, so the window can say why.
    void draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
              ui::IconSet& icons, const std::vector<std::string>& titles, std::size_t active,
              std::uint64_t id, bool can_add, Clock::time_point now);

    // Scrolls to the tab shown at the next draw, wherever the user has scrolled.
    void reveal();

    // Not drawn this frame (one tab only): claims nothing.
    void not_drawn();

    [[nodiscard]] bool claims(float x, float y) const;
    // A tab, its ×, the number or a usable + is there.
    [[nodiscard]] bool clickable_at(float x, float y) const;

    // The tab at a point, its × included.
    [[nodiscard]] std::optional<std::size_t> tab_at(float x, float y) const;

    void pointer(const ui::PointerEvent& event, Clock::time_point now);

    [[nodiscard]] bool animating() const noexcept { return scroller_.animating(); }

    // The tabs' rectangles as last drawn, those scrolled out of strip_rect() too (tests).
    [[nodiscard]] const std::vector<ui::Rect>& tab_rects() const noexcept { return tabs_; }

    [[nodiscard]] const std::vector<ui::Rect>& close_rects() const noexcept { return closes_; }

    [[nodiscard]] const ui::Rect& add_rect() const noexcept { return add_; }

    // Where the tabs show, and the number's button: empty while they all fit (tests).
    [[nodiscard]] const ui::Rect& strip_rect() const noexcept { return strip_; }

    [[nodiscard]] const ui::Rect& list_rect() const noexcept { return list_; }

private:
    enum class Part : std::uint8_t { tab, close, add, list };

    struct Hit {
        Part part{Part::tab};
        std::size_t index{0};

        bool operator==(const Hit&) const = default;
    };

    [[nodiscard]] std::optional<Hit> hit(float x, float y) const;
    // The rectangles of count tabs in bounds_, scrolled to the one shown when it is another tab or
    // the room changed. Tabs opened or closed beside it keep it in view, unless the user had
    // scrolled away from it.
    void lay_out(std::size_t count, std::size_t active, std::uint64_t id, Clock::time_point now);
    void draw_tab(ui::Renderer& renderer, const theme::Palette& palette, ui::IconSet& icons,
                  const std::string& title, std::size_t index, bool shown) const;
    void draw_list(ui::Renderer& renderer, const theme::Palette& palette) const;
    void draw_add(ui::Renderer& renderer, const theme::Palette& palette) const;

    std::function<void()> redraw_;
    Handlers handlers_;
    ui::Rect bounds_{};
    std::vector<ui::Rect> tabs_;    // as last drawn
    std::vector<ui::Rect> closes_;  // each tab's ×
    ui::Rect strip_{};
    ui::Rect add_{};
    ui::Rect list_{};
    bool can_add_{true};
    ui::Scroller scroller_;
    // What the bar was last scrolled for.
    std::uint64_t id_{0};
    std::size_t active_{0};
    std::size_t count_{0};
    float room_{0.0F};
    bool reveal_{false};
    bool close_pressed_{false};                       // the last press was on a ×
    bool in_view_{false};                             // the tab shown, once the bar comes to rest
    std::optional<std::pair<float, float>> pointer_;  // over the bar
    std::optional<Hit> hovered_;
};

}  // namespace nordend::views
