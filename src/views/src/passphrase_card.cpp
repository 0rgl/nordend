#include "nordend/views/passphrase_card.hpp"

#include <algorithm>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/ui/text_field.hpp"

namespace nordend::views {
namespace {

constexpr float kCardWidth = 480.0F;
constexpr float kMargin = 24.0F;
constexpr float kPadding = 24.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kTextSize = 13.0F;
constexpr float kTitleRow = 30.0F;
constexpr float kTextRow = 26.0F;
constexpr float kFieldHeight = 34.0F;
constexpr float kFieldPad = 12.0F;
constexpr float kProblemRow = 40.0F;
constexpr float kButtonHeight = 34.0F;
constexpr float kButtonGap = 8.0F;
constexpr float kButtonPad = 28.0F;
constexpr float kButtonWidth = 116.0F;

}  // namespace

PassphraseCard::PassphraseCard(Handlers handlers) : handlers_{std::move(handlers)} {}

void PassphraseCard::open(const std::string& name) {
    secret_.clear();
    title_ = core::trf("Unlock “{}”", name);
    problem_.clear();
    open_ = true;
    busy_ = false;
    given_up_ = false;
    buttons_.fill({});
    hovered_.reset();
    handlers_.redraw();
}

void PassphraseCard::close() {
    secret_.clear();
    busy_ = false;
    buttons_.fill({});
    if (std::exchange(open_, false)) {
        handlers_.redraw();
    }
}

void PassphraseCard::fail(std::string problem) {
    if (!open_) {
        return;
    }
    secret_.clear();
    busy_ = false;
    problem_ = std::move(problem);
    handlers_.redraw();
}

void PassphraseCard::give_up(std::string problem) {
    given_up_ = true;
    fail(std::move(problem));
}

void PassphraseCard::submit() {
    if (!can_submit()) {
        return;
    }
    busy_ = true;
    problem_.clear();
    handlers_.redraw();
    handlers_.submit(secret_.view());
    secret_.clear();
}

void PassphraseCard::cancel() {
    close();
    handlers_.cancel();
}

void PassphraseCard::type(const ui::KeyEvent& event) {
    if (event.modifiers.alt || event.modifiers.super) {
        return;
    }
    if (event.keysym == XKB_KEY_BackSpace) {
        if (event.modifiers.ctrl) {
            secret_.clear();
        } else {
            secret_.erase_last_character();
        }
    } else if (!event.modifiers.ctrl && ui::typable(event.text)) {
        secret_.append(event.text);
    } else {
        return;
    }
    problem_.clear();
    handlers_.redraw();
}

bool PassphraseCard::key(const ui::KeyEvent& event) {
    if (!open_) {
        return false;
    }
    if (event.keysym == XKB_KEY_Escape) {
        cancel();
    } else if (event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter) {
        if (!event.repeat) {
            submit();
        }
    } else if (can_type()) {
        type(event);
    }
    return true;
}

std::optional<std::size_t> PassphraseCard::button_at(float x, float y) const {
    if (buttons_.at(kCancel).contains(x, y)) {
        return kCancel;
    }
    if (can_submit() && buttons_.at(kUnlock).contains(x, y)) {
        return kUnlock;
    }
    return std::nullopt;
}

void PassphraseCard::pointer(const ui::PointerEvent& event) {
    if (!open_) {
        return;
    }
    using Kind = ui::PointerEvent::Kind;
    const std::optional<std::size_t> over =
        event.kind == Kind::leave ? std::nullopt : button_at(event.x, event.y);
    if (over != hovered_) {
        hovered_ = over;
        handlers_.redraw();
    }
    if (event.kind == Kind::press && event.button == ui::PointerButton::left && over) {
        if (*over == kUnlock) {
            submit();
        } else {
            cancel();
        }
    }
}

void PassphraseCard::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                          const theme::Palette& palette) {
    if (!open_) {
        return;
    }
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.55F));
    const float width = std::min(kCardWidth, std::max(1.0F, bounds.width - (2.0F * kMargin)));
    const float height =
        kPadding + kTitleRow + kTextRow + kFieldHeight + kProblemRow + kButtonHeight + kPadding;
    const ui::Rect card{bounds.x + ((bounds.width - width) / 2.0F),
                        bounds.y + ((bounds.height - height) / 2.0F), width, height};
    renderer.draw_box(card, {.fill = palette.surface_container_high,
                             .radius = ui::Corners::all(14.0F),
                             .border_width = 1.0F,
                             .border = palette.outline_variant});
    renderer.push_clip(card);
    const float left = card.x + kPadding;
    const float room = std::max(0.0F, width - (2.0F * kPadding));
    float y = card.y + kPadding;
    renderer.draw_text(title_, left, y, kTitleSize, palette.on_surface, room, ui::Ellipsis::middle);
    y += kTitleRow;
    renderer.draw_text(core::tr("Type the passphrase of this encrypted disk"), left, y, kTextSize,
                       palette.on_surface_variant, room);
    y += kTextRow;

    const ui::Rect field{left, y, room, kFieldHeight};
    renderer.draw_box(field, {.fill = palette.surface_container_highest,
                              .radius = ui::Corners::all(8.0F),
                              .border_width = 1.5F,
                              .border = can_type() ? palette.primary : palette.outline_variant});
    std::string dots;
    for (std::size_t i = secret_.characters(); i > 0; --i) {
        dots += "•";
    }
    // Too long for the field: keep the end in sight.
    const ui::Rect inside{field.x + kFieldPad, field.y, std::max(1.0F, room - (2.0F * kFieldPad)),
                          field.height};
    const float dots_width = dots.empty() ? 0.0F : text_width(renderer, dots, kTextSize);
    const float dots_x = std::min(inside.x, inside.right() - 2.0F - dots_width);
    renderer.push_clip(inside);
    if (!dots.empty()) {
        renderer.draw_text(dots, dots_x, y + ((kFieldHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                           palette.on_surface);
    }
    if (can_type()) {
        renderer.fill_rect({dots_x + dots_width, y + 8.0F, 1.5F, kFieldHeight - 16.0F},
                           palette.primary);
    }
    renderer.pop_clip();
    y += kFieldHeight;

    if (busy_) {
        renderer.draw_text(core::tr("Unlocking…"), left, y + 9.0F, kTextSize,
                           palette.on_surface_variant, room);
    } else {
        renderer.draw_text(problem_, left, y + 9.0F, kTextSize, palette.error, room);
    }
    y += kProblemRow;

    // TRANSLATORS: a button; the key after the spaces presses it, keep it
    const std::string cancel_label{core::tr("Cancel   Esc")};
    // TRANSLATORS: a button; the key after the spaces presses it, keep it
    const std::string unlock_label{core::tr("Unlock   ↵")};
    const float half = std::max(0.0F, (room - kButtonGap) / 2.0F);
    const auto button_width = [&](const std::string& label) {
        return std::min(
            half, std::max(kButtonWidth, text_width(renderer, label, kTextSize) + kButtonPad));
    };
    const float unlock_width = button_width(unlock_label);
    const float cancel_width = button_width(cancel_label);
    buttons_.at(kUnlock) = {card.right() - kPadding - unlock_width, y, unlock_width, kButtonHeight};
    buttons_.at(kCancel) = {buttons_.at(kUnlock).x - kButtonGap - cancel_width, y, cancel_width,
                            kButtonHeight};
    const auto draw_button = [&](std::size_t index, const std::string& label, ui::Color fill,
                                 ui::Color text) {
        const ui::Rect& button = buttons_.at(index);
        renderer.draw_box(button, {.fill = fill, .radius = ui::Corners::all(8.0F)});
        renderer.draw_text(label, button.x + 14.0F,
                           button.y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F, kTextSize, text,
                           std::max(1.0F, button.width - 20.0F));
    };
    draw_button(kCancel, cancel_label,
                hovered_ == kCancel ? palette.surface_bright : palette.surface_container_highest,
                palette.on_surface);
    if (can_submit()) {
        draw_button(kUnlock, unlock_label,
                    hovered_ == kUnlock ? palette.primary_container : palette.primary,
                    hovered_ == kUnlock ? palette.on_primary_container : palette.on_primary);
    } else {
        draw_button(kUnlock, unlock_label, palette.surface_container_highest, palette.outline);
    }
    renderer.pop_clip();
}

}  // namespace nordend::views
