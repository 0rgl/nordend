#include "nordend/views/operations_panel.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "nordend/core/i18n.hpp"
#include "nordend/views/shortcuts_overlay.hpp"

namespace nordend::views {
namespace {

constexpr float kCardWidth = 540.0F;
constexpr float kMinCardHeight = 160.0F;
constexpr float kMargin = 32.0F;
constexpr float kPadding = 22.0F;
constexpr float kHeadHeight = 40.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kSectionSize = 11.0F;
constexpr float kSectionHeight = 26.0F;
constexpr float kSectionGap = 14.0F;
constexpr float kTextSize = 13.0F;
constexpr float kSmallSize = 12.0F;
constexpr float kButtonHeight = 28.0F;
constexpr float kButtonPadX = 12.0F;
constexpr float kButtonGap = 8.0F;
constexpr float kCloseSize = 28.0F;
constexpr float kIconSize = 16.0F;
constexpr float kActiveHeight = 104.0F;
constexpr float kQueuedRowHeight = 38.0F;
constexpr float kRecentRowHeight = 44.0F;
constexpr float kProgressHeight = 4.0F;
constexpr float kEmptyHeight = 48.0F;

float measure_button_width(ui::Renderer& renderer, std::string_view label) {
    const float text =
        renderer.fonts().layout(label, kSmallSize, renderer.scale()).width / renderer.scale();
    return std::max(64.0F, text + (2.0F * kButtonPadX));
}

}  // namespace

OperationsPanel::OperationsPanel(Callbacks callbacks) : callbacks_{std::move(callbacks)} {}

void OperationsPanel::open() {
    if (!open_) {
        open_ = true;
        hovered_.reset();
        scroller_.jump_to(0.0F);
        if (callbacks_.redraw) {
            callbacks_.redraw();
        }
    }
}

void OperationsPanel::close() {
    if (open_) {
        open_ = false;
        hovered_.reset();
        scroll_bar_.reset();
        if (callbacks_.redraw) {
            callbacks_.redraw();
        }
    }
}

void OperationsPanel::toggle() {
    if (open_) {
        close();
    } else {
        open();
    }
}

void OperationsPanel::set_snapshot(OperationsSnapshot snapshot) {
    snapshot_ = std::move(snapshot);
    if (open_ && callbacks_.redraw) {
        callbacks_.redraw();
    }
}

std::optional<std::size_t> OperationsPanel::button_at(float x, float y) const {
    for (std::size_t i = 0; i < buttons_.size(); ++i) {
        if (buttons_.at(i).rect.contains(x, y)) {
            return i;
        }
    }
    return std::nullopt;
}

bool OperationsPanel::clickable_at(float x, float y) const {
    return open_ && (button_at(x, y).has_value() || scroll_bar_.claims(x, y));
}

void OperationsPanel::activate(const HitButton& button) {
    switch (button.action) {
        case Action::close:
            close();
            break;
        case Action::toggle_pause:
            if (callbacks_.toggle_pause) {
                callbacks_.toggle_pause();
            }
            break;
        case Action::cancel:
            if (callbacks_.cancel) {
                callbacks_.cancel(button.id);
            }
            break;
        case Action::clear_recent:
            if (callbacks_.clear_recent) {
                callbacks_.clear_recent();
            }
            break;
        case Action::retry:
            if (callbacks_.retry) {
                callbacks_.retry(button.id);
            }
            break;
    }
}

void OperationsPanel::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    if (!open_) {
        return;
    }
    using Kind = ui::PointerEvent::Kind;
    switch (event.kind) {
        case Kind::scroll:
            if (event.wheel_y != 0.0F) {
                scroller_.wheel(event.wheel_y, now);
            } else if (event.scroll_y != 0.0F) {
                scroller_.finger(event.scroll_y, now);
            }
            if (event.scroll_finger && event.scroll_stop) {
                scroller_.release(now);
            }
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            return;
        case Kind::press:
            if (event.button != ui::PointerButton::left) {
                return;
            }
            if (scroll_bar_.press(event.x, event.y, scroller_, now)) {
                if (callbacks_.redraw) {
                    callbacks_.redraw();
                }
                return;
            }
            if (const std::optional<std::size_t> hit = button_at(event.x, event.y)) {
                const HitButton button = buttons_.at(*hit);
                activate(button);
                return;
            }
            if (!card_.contains(event.x, event.y)) {
                close();
            }
            return;
        case Kind::release:
            if (event.button == ui::PointerButton::left && scroll_bar_.release()) {
                scroll_bar_.set_hovered(scroll_bar_.claims(event.x, event.y));
                if (callbacks_.redraw) {
                    callbacks_.redraw();
                }
            }
            return;
        case Kind::enter:
        case Kind::motion: {
            if (scroll_bar_.drag(event.x, event.y, scroller_)) {
                if (callbacks_.redraw) {
                    callbacks_.redraw();
                }
                return;
            }
            bool changed = scroll_bar_.set_hovered(scroll_bar_.claims(event.x, event.y));
            const std::optional<std::size_t> over = button_at(event.x, event.y);
            if (over != hovered_) {
                hovered_ = over;
                changed = true;
            }
            if (changed && callbacks_.redraw) {
                callbacks_.redraw();
            }
            return;
        }
        case Kind::leave: {
            scroll_bar_.release();
            bool changed = scroll_bar_.set_hovered(false);
            if (hovered_.has_value()) {
                hovered_.reset();
                changed = true;
            }
            if (changed && callbacks_.redraw) {
                callbacks_.redraw();
            }
            return;
        }
    }
}

bool OperationsPanel::key(const ui::KeyEvent& event, Clock::time_point now) {
    if (!open_) {
        return false;
    }
    if (event.modifiers.ctrl || event.modifiers.alt) {
        return true;
    }
    const float page = std::max(kArrowStep, list_.height - kArrowStep);
    const float from = scroller_.destination();
    switch (event.keysym) {
        case XKB_KEY_Escape:
            close();
            break;
        case XKB_KEY_space:
        case XKB_KEY_p:
        case XKB_KEY_P:
            if (snapshot_.active && callbacks_.toggle_pause) {
                callbacks_.toggle_pause();
            }
            break;
        case XKB_KEY_Down:
        case XKB_KEY_j:
            scroller_.glide_to(from + kArrowStep, now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        case XKB_KEY_Up:
        case XKB_KEY_k:
            scroller_.glide_to(from - kArrowStep, now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        case XKB_KEY_Page_Down:
            scroller_.glide_to(from + page, now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        case XKB_KEY_Page_Up:
            scroller_.glide_to(from - page, now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        case XKB_KEY_Home:
            scroller_.glide_to(0.0F, now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        case XKB_KEY_End:
            scroller_.glide_to(scroller_.max_offset(), now);
            if (callbacks_.redraw) {
                callbacks_.redraw();
            }
            break;
        default:
            break;
    }
    return true;
}

void OperationsPanel::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                           const theme::Palette& palette, ui::IconSet& icons,
                           Clock::time_point now) {
    buttons_.clear();
    if (!open_) {
        card_ = {};
        list_ = {};
        return;
    }

    const bool empty = !snapshot_.active && snapshot_.queued.empty() && snapshot_.recent.empty();
    float content = 0.0F;
    if (empty) {
        content = kEmptyHeight;
    } else {
        bool first = true;
        if (snapshot_.active) {
            content += kSectionHeight + kActiveHeight;
            first = false;
        }
        if (!snapshot_.queued.empty()) {
            content += (first ? 0.0F : kSectionGap) + kSectionHeight +
                       (static_cast<float>(snapshot_.queued.size()) * kQueuedRowHeight);
            first = false;
        }
        if (!snapshot_.recent.empty()) {
            content += (first ? 0.0F : kSectionGap) + kSectionHeight +
                       (static_cast<float>(snapshot_.recent.size()) * kRecentRowHeight);
        }
    }

    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.45F));
    const float width = std::max(260.0F, std::min(kCardWidth, bounds.width - (2.0F * kMargin)));
    const float max_height = std::max(kMinCardHeight, bounds.height - (2.0F * kMargin));
    const float wanted_height = kPadding + kHeadHeight + content + kPadding;
    const float height = std::clamp(wanted_height, kMinCardHeight, max_height);
    card_ = {bounds.x + ((bounds.width - width) / 2.0F),
             bounds.y + ((bounds.height - height) / 2.0F), width, height};
    renderer.draw_box(card_, {.fill = palette.surface_container_high,
                              .radius = ui::Corners::all(14.0F),
                              .border_width = 1.0F,
                              .border = palette.outline_variant});

    // Header: title and close button.
    const float left = card_.x + kPadding;
    const float inner_width = width - (2.0F * kPadding);
    const ui::Rect close_rect{card_.right() - kPadding - kCloseSize, card_.y + kPadding - 2.0F,
                              kCloseSize, kCloseSize};
    const std::size_t close_index = buttons_.size();
    buttons_.push_back({.rect = close_rect, .action = Action::close, .id = 0});
    const bool close_hovered = hovered_ == close_index;
    if (close_hovered) {
        renderer.draw_box(close_rect, {.fill = palette.surface_container_highest,
                                       .radius = ui::Corners::all(6.0F)});
    }
    icons.draw(renderer, "x", close_rect.x + ((kCloseSize - kIconSize) / 2.0F),
               close_rect.y + ((kCloseSize - kIconSize) / 2.0F), kIconSize,
               close_hovered ? palette.on_surface : palette.on_surface_variant);
    renderer.draw_text(core::tr("Operations"), left, card_.y + kPadding, kTitleSize,
                       palette.on_surface, inner_width - kCloseSize - 8.0F);

    list_ = {card_.x, card_.y + kPadding + kHeadHeight, card_.width,
             std::max(1.0F, card_.height - (2.0F * kPadding) - kHeadHeight)};
    scroller_.set_extent(content, list_.height);
    scroller_.advance(now);
    const float offset = scroller_.offset();

    const auto draw_button = [&](const ui::Rect& rect, std::string_view label, Action action,
                                 fs::TransferId id, bool danger) {
        const ui::Rect visible{std::max(rect.x, list_.x), std::max(rect.y, list_.y), 0.0F, 0.0F};
        const float right = std::min(rect.right(), list_.right());
        const float bottom = std::min(rect.bottom(), list_.bottom());
        const bool shown = right > visible.x && bottom > visible.y;
        const std::size_t index = buttons_.size();
        if (shown) {
            buttons_.push_back(
                {.rect = {visible.x, visible.y, right - visible.x, bottom - visible.y},
                 .action = action,
                 .id = id});
        }
        const bool is_hovered = shown && hovered_ == index;
        ui::Color fill = palette.surface_container_highest;
        ui::Color text = palette.on_surface;
        if (is_hovered) {
            fill = danger ? palette.error_container : palette.surface_bright;
            text = danger ? palette.on_error_container : palette.on_surface;
        }
        renderer.draw_box(rect, {.fill = fill, .radius = ui::Corners::all(7.0F)});
        const float text_w =
            renderer.fonts().layout(label, kSmallSize, renderer.scale()).width / renderer.scale();
        renderer.draw_text(label, rect.x + ((rect.width - text_w) / 2.0F),
                           rect.y + ((rect.height - kSmallSize) / 2.0F) - 2.0F, kSmallSize, text,
                           rect.width - 8.0F);
    };

    renderer.push_clip(list_);
    float y = list_.y - offset;

    if (empty) {
        renderer.draw_text(core::tr("No operations"), left, y + 14.0F, kTextSize,
                           palette.on_surface_variant, inner_width);
    } else {
        bool first = true;
        if (snapshot_.active) {
            const ActiveOperation& active = *snapshot_.active;
            renderer.draw_text(upper_case(core::tr("Active")), left, y + 4.0F, kSectionSize,
                               palette.primary, inner_width);
            y += kSectionHeight;
            const ui::Rect box{left, y, inner_width, kActiveHeight};
            renderer.draw_box(box, {.fill = palette.surface_container,
                                    .radius = ui::Corners::all(10.0F),
                                    .border_width = 1.0F,
                                    .border = palette.outline_variant});
            const float pad = 12.0F;
            const float row_left = box.x + pad;
            const float row_w = box.width - (2.0F * pad);
            renderer.draw_text(active.title, row_left, box.y + pad, kTextSize, palette.on_surface,
                               row_w, ui::Ellipsis::middle);
            std::string detail = active.detail;
            if (detail.empty() && active.paused) {
                detail = core::tr("Paused");
            }
            renderer.draw_text(detail, row_left, box.y + pad + 21.0F, kSmallSize,
                               palette.on_surface_variant, row_w, ui::Ellipsis::middle);
            const ui::Rect bar{row_left, box.y + pad + 44.0F, row_w, kProgressHeight};
            renderer.draw_box(
                bar, {.fill = palette.surface_container_highest, .radius = ui::Corners::all(2.0F)});
            if (active.fraction >= 0.0F) {
                const float fill_w = bar.width * std::clamp(active.fraction, 0.0F, 1.0F);
                if (fill_w > 0.0F) {
                    renderer.draw_box({bar.x, bar.y, fill_w, bar.height},
                                      {.fill = active.paused ? palette.outline : palette.primary,
                                       .radius = ui::Corners::all(2.0F)});
                }
            }
            const std::string cancel_label = core::tr("Cancel");
            const std::string pause_label = active.paused ? core::tr("Resume") : core::tr("Pause");
            const float cancel_w = measure_button_width(renderer, cancel_label);
            const float pause_w = measure_button_width(renderer, pause_label);
            const float btn_y = box.bottom() - pad - kButtonHeight;
            const ui::Rect cancel_rect{box.right() - pad - cancel_w, btn_y, cancel_w,
                                       kButtonHeight};
            const ui::Rect pause_rect{cancel_rect.x - kButtonGap - pause_w, btn_y, pause_w,
                                      kButtonHeight};
            draw_button(pause_rect, pause_label, Action::toggle_pause, active.id, false);
            draw_button(cancel_rect, cancel_label, Action::cancel, active.id, true);
            y += kActiveHeight;
            first = false;
        }

        if (!snapshot_.queued.empty()) {
            if (!first) {
                y += kSectionGap;
            }
            renderer.draw_text(upper_case(core::trf("Queued ({})", snapshot_.queued.size())), left,
                               y + 4.0F, kSectionSize, palette.on_surface_variant, inner_width);
            y += kSectionHeight;
            const std::string cancel_label = core::tr("Cancel");
            const float cancel_w = measure_button_width(renderer, cancel_label);
            for (const QueuedOperation& item : snapshot_.queued) {
                const ui::Rect cancel_rect{left + inner_width - cancel_w,
                                           y + ((kQueuedRowHeight - kButtonHeight) / 2.0F),
                                           cancel_w, kButtonHeight};
                renderer.draw_text(
                    item.title, left, y + ((kQueuedRowHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                    palette.on_surface, std::max(1.0F, inner_width - cancel_w - 12.0F),
                    ui::Ellipsis::middle);
                draw_button(cancel_rect, cancel_label, Action::cancel, item.id, true);
                y += kQueuedRowHeight;
            }
            first = false;
        }

        if (!snapshot_.recent.empty()) {
            if (!first) {
                y += kSectionGap;
            }
            const std::string clear_label = core::tr("Clear");
            const float clear_w = measure_button_width(renderer, clear_label);
            renderer.draw_text(upper_case(core::tr("Recent")), left, y + 4.0F, kSectionSize,
                               palette.on_surface_variant,
                               std::max(1.0F, inner_width - clear_w - 12.0F));
            draw_button({left + inner_width - clear_w, y - 2.0F, clear_w, kButtonHeight - 4.0F},
                        clear_label, Action::clear_recent, 0, false);
            y += kSectionHeight;
            for (const FinishedOperation& item : snapshot_.recent) {
                float text_w = inner_width;
                if (item.retry_id != 0 && item.retry_count > 0) {
                    const std::string retry_label = core::trnf("Retry {} File", "Retry {} Files",
                                                               item.retry_count, item.retry_count);
                    const float retry_w = measure_button_width(renderer, retry_label);
                    const ui::Rect retry_rect{left + inner_width - retry_w,
                                              y + ((kRecentRowHeight - kButtonHeight) / 2.0F),
                                              retry_w, kButtonHeight};
                    draw_button(retry_rect, retry_label, Action::retry, item.retry_id, false);
                    text_w = std::max(1.0F, inner_width - retry_w - 12.0F);
                }
                renderer.draw_text(item.title, left, y + 4.0F, kTextSize, palette.on_surface,
                                   text_w, ui::Ellipsis::middle);
                renderer.draw_text(item.status, left, y + 23.0F, kSmallSize,
                                   item.error ? palette.error : palette.on_surface_variant, text_w,
                                   ui::Ellipsis::middle);
                y += kRecentRowHeight;
            }
        }
    }

    renderer.pop_clip();
    scroll_bar_.place(list_, scroller_, now);
    scroll_bar_.draw(renderer, palette);
}

}  // namespace nordend::views
