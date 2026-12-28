#include "nordend/views/tab_bar.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace nordend::views {
namespace {

constexpr float kPadding = 8.0F;     // before the first tab
constexpr float kGap = 2.0F;         // between tabs
constexpr float kTop = 5.0F;         // above the tabs: they stand on the bar's bottom line
constexpr float kInset = 12.0F;      // before a tab's title
constexpr float kCloseSize = 22.0F;  // the ×'s hover box
constexpr float kCloseIcon = 14.0F;
constexpr float kAddSize = 26.0F;
constexpr float kListWidth = 36.0F;    // the button with the number of tabs
constexpr float kAccentHeight = 2.0F;  // the line on top of the tab shown
constexpr float kTextSize = 13.0F;
constexpr float kRadius = 8.0F;

bool inside(const ui::Rect& rect, float x, float y) {
    return !rect.empty() && x >= rect.x && x < rect.right() && y >= rect.y && y < rect.bottom();
}

}  // namespace

TabBar::TabBar(std::function<void()> redraw, Handlers handlers)
    : redraw_{std::move(redraw)}, handlers_{std::move(handlers)} {}

void TabBar::lay_out(std::size_t count, std::size_t active, std::uint64_t id,
                     Clock::time_point now) {
    const float number = static_cast<float>(std::max<std::size_t>(count, 1));
    const float gaps = kGap * (number - 1.0F);
    const float top = bounds_.y + kTop;
    const float height = bounds_.height - kTop;
    const float left = bounds_.x + kPadding;
    float room = std::max(0.0F, bounds_.width - (2.0F * kPadding) - kAddSize - kGap);
    const bool overflows = (kMinWidth * number) + gaps > room;
    if (overflows) {
        room = std::max(0.0F, room - kListWidth - kGap);
    }
    const float width = std::clamp((room - gaps) / number, kMinWidth, kMaxWidth);
    const float step = width + kGap;

    scroller_.set_extent((width * number) + gaps, room);
    const float start = step * static_cast<float>(active);
    const float last = start + width - room;  // the offset that shows it whole at the right
    if (count_ == 0 || room != room_) {
        scroller_.jump_to(std::max(std::min(scroller_.destination(), start), last));
    } else if (id != id_ || reveal_ || (in_view_ && (active != active_ || count != count_))) {
        // Also when it is in view already: a flick still coasting would carry it out.
        scroller_.glide_to(std::max(std::min(scroller_.destination(), start), last), now, false);
    }
    reveal_ = false;
    id_ = id;
    active_ = active;
    count_ = count;
    room_ = room;
    const float to = scroller_.destination();
    in_view_ = to <= start + 0.5F && to >= last - 0.5F;
    scroller_.advance(now);

    tabs_.clear();
    closes_.clear();
    float x = left - scroller_.offset();
    for (std::size_t i = 0; i < count; ++i) {
        const ui::Rect tab{x, top, width, height};
        tabs_.push_back(tab);
        closes_.push_back({tab.right() - kCloseSize - 6.0F, top + ((height - kCloseSize) / 2.0F),
                           kCloseSize, kCloseSize});
        x += step;
    }
    const float button = top + ((height - kAddSize) / 2.0F);
    if (overflows) {
        strip_ = {left, bounds_.y, room, bounds_.height};
        list_ = {strip_.right() + kGap, button, kListWidth, kAddSize};
        add_ = {list_.right() + kGap, button, kAddSize, kAddSize};
    } else {
        strip_ = {bounds_.x, bounds_.y, bounds_.width, bounds_.height};
        list_ = {};
        add_ = {x + kGap, button, kAddSize, kAddSize};
    }
}

void TabBar::draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                  ui::IconSet& icons, const std::vector<std::string>& titles, std::size_t active,
                  std::uint64_t id, bool can_add, Clock::time_point now) {
    bounds_ = bounds;
    can_add_ = can_add;
    lay_out(titles.size(), active, id, now);
    // The tabs may have moved under a pointer that did not.
    hovered_ = pointer_ ? hit(pointer_->first, pointer_->second) : std::nullopt;
    renderer.fill_background(bounds, palette.surface_container_low);

    renderer.push_clip(strip_);
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].right() > strip_.x && tabs_[i].x < strip_.right()) {
            draw_tab(renderer, palette, icons, titles[i], i, i == active);
        }
    }
    renderer.pop_clip();
    if (!list_.empty()) {
        draw_list(renderer, palette);
    }
    draw_add(renderer, palette);

    // The bar's bottom line, broken under the tab shown, which opens onto the view below.
    float from = bounds.right();
    float to = bounds.right();
    if (active < tabs_.size()) {
        from = std::clamp(tabs_[active].x, strip_.x, strip_.right());
        to = std::clamp(tabs_[active].right(), strip_.x, strip_.right());
    }
    const float y = bounds.bottom() - 1.0F;
    const float line = 1.0F / renderer.scale();
    renderer.fill_rect({bounds.x, y, from - bounds.x, line}, palette.outline_variant);
    renderer.fill_rect({to, y, bounds.right() - to, line}, palette.outline_variant);
}

void TabBar::draw_tab(ui::Renderer& renderer, const theme::Palette& palette, ui::IconSet& icons,
                      const std::string& title, std::size_t index, bool shown) const {
    const ui::Rect& tab = tabs_[index];
    const ui::Rect& close = closes_[index];
    const bool over = hovered_ && hovered_->index == index &&
                      (hovered_->part == Part::tab || hovered_->part == Part::close);
    if (shown) {
        renderer.draw_box(tab, {.fill = palette.surface,
                                .radius = {.top_left = kRadius, .top_right = kRadius},
                                .border_width = 1.0F,
                                .border = palette.outline_variant});
        renderer.fill_rect({tab.x + kRadius, tab.y, tab.width - (2.0F * kRadius), kAccentHeight},
                           palette.primary);
        renderer.fill_rect({tab.x + 1.0F, bounds_.bottom() - 1.0F, tab.width - 2.0F, 1.0F},
                           palette.surface);
    } else if (over) {
        renderer.draw_box(tab, {.fill = palette.surface_container,
                                .radius = {.top_left = kRadius, .top_right = kRadius}});
    }
    const ui::Color text = shown || over ? palette.on_surface : palette.on_surface_variant;
    renderer.draw_text(title, tab.x + kInset, tab.y + ((tab.height - kTextSize) / 2.0F) - 2.0F,
                       kTextSize, text, std::max(1.0F, close.x - (tab.x + kInset) - 4.0F));
    if (shown || over) {
        if (hovered_ == Hit{.part = Part::close, .index = index}) {
            renderer.draw_box(close, {.fill = palette.surface_container_highest,
                                      .radius = ui::Corners::all(kCloseSize / 2.0F)});
        }
        icons.draw(renderer, "x", close.x + ((kCloseSize - kCloseIcon) / 2.0F),
                   close.y + ((kCloseSize - kCloseIcon) / 2.0F), kCloseIcon,
                   palette.on_surface_variant);
    }
}

void TabBar::draw_list(ui::Renderer& renderer, const theme::Palette& palette) const {
    const bool over = hovered_ && hovered_->part == Part::list;
    renderer.draw_box(list_,
                      {.fill = over ? palette.surface_container_highest : palette.surface_container,
                       .radius = ui::Corners::all(kAddSize / 2.0F)});
    const std::string number = std::to_string(tabs_.size());
    const float width =
        renderer.fonts().layout(number, kTextSize, renderer.scale()).width / renderer.scale();
    renderer.draw_text(number, list_.x + ((list_.width - width) / 2.0F),
                       list_.y + ((list_.height - kTextSize) / 2.0F) - 2.0F, kTextSize,
                       palette.on_surface_variant);
}

// Two bars, as the icon font has no plus.
void TabBar::draw_add(ui::Renderer& renderer, const theme::Palette& palette) const {
    if (can_add_ && hovered_ && hovered_->part == Part::add) {
        renderer.draw_box(
            add_, {.fill = palette.surface_container, .radius = ui::Corners::all(kAddSize / 2.0F)});
    }
    const ui::Color color = can_add_ ? palette.on_surface_variant : palette.outline_variant;
    const float arm = 12.0F;
    const float thick = 1.5F;
    const float cx = add_.x + (kAddSize / 2.0F);
    const float cy = add_.y + (kAddSize / 2.0F);
    renderer.fill_rect({cx - (arm / 2.0F), cy - (thick / 2.0F), arm, thick}, color);
    renderer.fill_rect({cx - (thick / 2.0F), cy - (arm / 2.0F), thick, arm}, color);
}

void TabBar::not_drawn() {
    bounds_ = {};
    tabs_.clear();
    closes_.clear();
    strip_ = {};
    add_ = {};
    list_ = {};
    scroller_.jump_to(0.0F);
    count_ = 0;
    pointer_.reset();
    hovered_.reset();
}

void TabBar::reveal() {
    reveal_ = true;
    redraw_();
}

bool TabBar::claims(float x, float y) const { return inside(bounds_, x, y); }

std::optional<TabBar::Hit> TabBar::hit(float x, float y) const {
    if (inside(add_, x, y)) {
        return Hit{.part = Part::add};
    }
    if (inside(list_, x, y)) {
        return Hit{.part = Part::list};
    }
    if (!inside(strip_, x, y)) {
        return std::nullopt;  // tabs scrolled out of view
    }
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        if (inside(tabs_[i], x, y)) {
            return Hit{.part = inside(closes_[i], x, y) ? Part::close : Part::tab, .index = i};
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> TabBar::tab_at(float x, float y) const {
    const std::optional<Hit> over = hit(x, y);
    if (!over || (over->part != Part::tab && over->part != Part::close)) {
        return std::nullopt;
    }
    return over->index;
}

bool TabBar::clickable_at(float x, float y) const {
    const std::optional<Hit> over = hit(x, y);
    return over && (over->part != Part::add || can_add_);
}

void TabBar::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    using Kind = ui::PointerEvent::Kind;
    std::optional<Hit> over;
    pointer_.reset();
    if (event.kind != Kind::leave) {
        pointer_ = {event.x, event.y};
        over = hit(event.x, event.y);
    }
    if (over != hovered_) {
        hovered_ = over;
        redraw_();
    }
    if (event.kind == Kind::scroll) {
        // A wheel turns the bar whichever way it goes, and so do two fingers.
        const auto main = [](float x, float y) { return std::abs(x) > std::abs(y) ? x : y; };
        if (const float notches = main(event.wheel_x, event.wheel_y); notches != 0.0F) {
            scroller_.wheel(notches, now);
        } else if (const float pixels = main(event.scroll_x, event.scroll_y); pixels != 0.0F) {
            scroller_.finger(pixels, now);
        }
        if (event.scroll_finger && event.scroll_stop) {
            scroller_.release(now);
        }
        redraw_();
        return;
    }
    if (event.kind != Kind::press) {
        return;
    }
    // The first click of a double one may bring the tab into view, its × under the pointer.
    const bool slid_under = event.click_count > 1 && !close_pressed_;
    close_pressed_ = over && over->part == Part::close;
    if (!over || (event.button == ui::PointerButton::left && close_pressed_ && slid_under)) {
        close_pressed_ = false;
        return;
    }
    if (over->part == Part::add) {
        if (event.button == ui::PointerButton::left && handlers_.add) {
            handlers_.add();
        }
        return;
    }
    if (over->part == Part::list) {
        if (event.button == ui::PointerButton::left && handlers_.list) {
            handlers_.list(list_.x, list_.bottom());
        }
        return;
    }
    const bool close = event.button == ui::PointerButton::middle ||
                       (event.button == ui::PointerButton::left && over->part == Part::close);
    if (close) {
        if (handlers_.close) {
            handlers_.close(over->index);
        }
    } else if (event.button == ui::PointerButton::left && handlers_.select) {
        handlers_.select(over->index);
    }
}

}  // namespace nordend::views
