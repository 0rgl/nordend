#include "nordend/views/status_bar.hpp"

#include <algorithm>
#include <string_view>
#include <sys/statvfs.h>
#include <utility>

#include "draw_helpers.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/views/format.hpp"
#include "nordend/views/shortcuts.hpp"

namespace nordend::views {
namespace {

constexpr float kPadding = 16.0F;
constexpr float kTextSize = 12.0F;
constexpr float kButtonWidth = 30.0F;
constexpr float kButtonHeight = 22.0F;
constexpr float kButtonGap = 2.0F;
constexpr float kSplitGap = 8.0F;  // between the views' buttons and split
constexpr float kHelpGap = 10.0F;  // before "?"
constexpr float kIconSize = 16.0F;
constexpr float kProgressHeight = 2.0F;
constexpr float kTooltipHeight = 24.0F;
constexpr float kTooltipPadX = 10.0F;
constexpr float kTooltipKeyGap = 8.0F;
constexpr float kTooltipGap = 6.0F;
constexpr float kTooltipMargin = 8.0F;
constexpr std::string_view kStopKey = "Shift+Esc";  // shown next to a transfer's ×
constexpr std::array<std::string_view, StatusBar::kButtonCount> kIcons{
    "layout-columns", "layout-grid", "list-details", "columns-2", "settings", "help"};
constexpr std::array<Command, StatusBar::kButtonCount> kCommands{
    Command::columns_view, Command::grid_view,     Command::details_view,
    Command::toggle_split, Command::show_settings, Command::show_shortcuts};

}  // namespace

std::optional<FreeSpace> free_space_of(const std::filesystem::path& path) {
    struct statvfs info{};
    if (statvfs(path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return FreeSpace{.free = static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize,
                     .total = static_cast<std::uint64_t>(info.f_blocks) * info.f_frsize};
}

std::string status_of(const Folder& folder) {
    const fs::DirectoryModel& model = folder.model();
    const std::size_t count = folder.entries().size();
    if (model.error()) {
        return model.problem();
    }
    // Inside an archive: which kind, and that nothing changes there.
    std::string status;
    if (model.is_archive()) {
        status = core::trf("{} archive  ·  read-only  ·  ",
                           archive::format_name(model.archive_format()));
    }
    if (folder.selected_count() > 1) {
        return status + core::trf("{} of {} selected", folder.selected_count(), count);
    }
    if (model.searching()) {
        return core::trnf("Searching… {} item", "Searching… {} items", count, count);
    }
    if (model.loading()) {
        return status + core::trnf("{} item, loading…", "{} items, loading…", count, count);
    }
    status += core::trnf("{} item", "{} items", count, count);
    if (const std::size_t hidden = folder.hidden_count(); hidden > 0) {
        status += folder.filtered() ? core::trf(", {} filtered out", hidden)
                                    : core::trf(", {} hidden", hidden);
    }
    // An archive shown in part (damaged after some entries, or some left out): why.
    if (const std::string problem = model.problem(); !problem.empty()) {
        status += "  ·  " + problem;
    }
    return status;
}

StatusBar::StatusBar(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> redraw,
                     std::function<void(std::size_t view)> choose_view, std::function<void()> help)
    : loop_{loop},
      pool_{pool},
      redraw_{std::move(redraw)},
      choose_view_{std::move(choose_view)},
      help_{std::move(help)} {}

StatusBar::~StatusBar() {
    *alive_ = false;
    loop_.remove(message_timer_);
    loop_.remove(tooltip_timer_);
    if (job_) {
        job_->cancel();
    }
}

void StatusBar::update(const Folder& folder) {
    if (job_ || (known_ && path_ == folder.path() && revision_ == folder.model().revision())) {
        return;  // on its way, or known: a draw after the result checks again
    }
    if (folder.is_archive()) {
        // No free space inside an archive: it means nothing there.
        path_ = folder.path();
        revision_ = folder.model().revision();
        known_ = true;
        free_.reset();
        return;
    }
    path_ = folder.path();
    revision_ = folder.model().revision();
    known_ = true;
    job_ = pool_.submit(
        core::Priority::visible,
        [path = folder.base()](const core::CancelToken& /*token*/) { return free_space_of(path); },
        [this, alive = alive_](std::optional<FreeSpace> space) {
            if (!*alive) {
                return;
            }
            job_.reset();
            free_ = space;
            redraw_();
        });
}

void StatusBar::show_message(std::string text, bool error, std::chrono::milliseconds time) {
    loop_.remove(message_timer_);
    message_ = std::move(text);
    message_error_ = error;
    message_timer_ = loop_.add_timer(time, std::chrono::milliseconds{0}, [this] {
        message_timer_ = 0;
        message_.clear();
        redraw_();
    });
    redraw_();
}

void StatusBar::clear_message() {
    if (message_timer_ == 0) {
        return;
    }
    loop_.remove(message_timer_);
    message_timer_ = 0;
    message_.clear();
    redraw_();
}

void StatusBar::set_transfer(std::optional<TransferStatus> transfer) {
    transfer_ = std::move(transfer);
    if (!transfer_) {
        cancel_button_ = {};
        cancel_hovered_ = false;
        pause_button_ = {};
        pause_hovered_ = false;
        transfer_area_ = {};
        transfer_hovered_ = false;
    }
    redraw_();
}

void StatusBar::draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                     ui::IconSet& icons, const Folder& folder, std::size_t view,
                     bool split_available, bool split_active) {
    bounds_ = bounds;
    split_active_ = split_available && split_active;
    if (!split_available && hovered_ == kSplitButton) {
        hovered_.reset();
        static_cast<void>(clear_tooltip());
    }
    update(folder);
    renderer.fill_rect({bounds.x, bounds.y, bounds.width, 1.0F / renderer.scale()},
                       palette.outline_variant);

    // The buttons, from the right: "?", settings (when it has a handler), split (when available),
    // then the views.
    const float top = bounds.y + ((kHeight - kButtonHeight) / 2.0F);
    float x = bounds.right() - kPadding + kButtonGap;
    buttons_.fill({});
    for (std::size_t i = kButtonCount; i-- > 0;) {
        if ((i == kSplitButton && !split_available) || (i == kSettingsButton && !settings_)) {
            continue;
        }
        if (i == kSplitButton) {
            x -= kHelpGap;
        } else if (i == kViews - 1) {
            x -= split_available ? kSplitGap : kHelpGap;
        }
        x -= kButtonWidth + kButtonGap;
        buttons_.at(i) = {x, top, kButtonWidth, kButtonHeight};
    }
    for (std::size_t i = 0; i < kButtonCount; ++i) {
        const ui::Rect& button = buttons_.at(i);
        if (button.empty()) {
            continue;
        }
        const bool active = i == view || (i == kSplitButton && split_active_);
        if (active || hovered_ == i) {
            renderer.draw_box(button, {.fill = active ? palette.surface_container_highest
                                                      : palette.surface_container_high,
                                       .radius = ui::Corners::all(6.0F)});
        }
        ui::Color color = hovered_ == i ? palette.on_surface : palette.on_surface_variant;
        if (active) {
            color = palette.primary;
        }
        icons.draw(renderer, kIcons.at(i), button.x + ((kButtonWidth - kIconSize) / 2.0F),
                   button.y + ((kButtonHeight - kIconSize) / 2.0F), kIconSize, color);
    }

    // A transfer: its progress along the top edge, buttons to pause and stop it before the views'.
    float text_right = buttons_.front().x - kPadding;
    cancel_button_ = {};
    pause_button_ = {};
    transfer_area_ = {};
    if (transfer_) {
        if (transfer_->fraction >= 0.0F) {
            renderer.fill_rect(
                {bounds.x, bounds.y, bounds.width * std::clamp(transfer_->fraction, 0.0F, 1.0F),
                 kProgressHeight},
                transfer_->paused ? palette.outline : palette.primary);
        }
        cancel_button_ = {buttons_.front().x - kHelpGap - kButtonWidth, top, kButtonWidth,
                          kButtonHeight};
        if (cancel_hovered_) {
            renderer.draw_box(cancel_button_, {.fill = palette.surface_container_high,
                                               .radius = ui::Corners::all(6.0F)});
        }
        icons.draw(renderer, "x", cancel_button_.x + ((kButtonWidth - kIconSize) / 2.0F),
                   cancel_button_.y + ((kButtonHeight - kIconSize) / 2.0F), kIconSize,
                   cancel_hovered_ ? palette.error : palette.on_surface_variant);
        // Its key, quietly, left of the button.
        const float key_width =
            renderer.fonts().layout(kStopKey, kTextSize, renderer.scale()).width / renderer.scale();
        const float key_x = cancel_button_.x - 6.0F - key_width;
        renderer.draw_text(kStopKey, key_x, bounds.y + ((kHeight - kTextSize) / 2.0F) - 2.0F,
                           kTextSize, palette.outline);
        text_right = key_x - kPadding;
        if (pause_) {
            const std::string label = transfer_->paused ? core::tr("Resume") : core::tr("Pause");
            const float label_width =
                renderer.fonts().layout(label, kTextSize, renderer.scale()).width /
                renderer.scale();
            const float pause_w = label_width + 16.0F;
            pause_button_ = {key_x - 10.0F - pause_w, top, pause_w, kButtonHeight};
            if (pause_hovered_ || transfer_->paused) {
                renderer.draw_box(pause_button_,
                                  {.fill = pause_hovered_ ? palette.surface_container_highest
                                                          : palette.surface_container_high,
                                   .radius = ui::Corners::all(6.0F)});
            }
            ui::Color label_color =
                pause_hovered_ ? palette.on_surface : palette.on_surface_variant;
            if (transfer_->paused) {
                label_color = palette.primary;
            }
            renderer.draw_text(label, pause_button_.x + 8.0F,
                               bounds.y + ((kHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                               label_color);
            text_right = pause_button_.x - kPadding;
        }
    }

    // The message, else a transfer, else the status and the free space; cut in the middle when
    // the buttons leave too little room.
    std::string text = message_;
    ui::Color color = message_error_ ? palette.error : palette.on_surface;
    if (message_.empty() && transfer_) {
        text = transfer_->text;
        color = transfer_hovered_ ? palette.primary : palette.on_surface;
        if (open_operations_ && text_right > bounds.x + kPadding) {
            transfer_area_ = {bounds.x + kPadding, bounds.y, text_right - (bounds.x + kPadding),
                              bounds.height};
        }
    } else if (message_.empty()) {
        text = status_of(folder);
        if (free_ && !folder.model().error()) {
            text += core::trf("  ·  {} free of {}", format_size(free_->free),
                              format_size(free_->total));
        }
        const bool problem =
            !folder.model().problem().empty() && (!folder.is_search() || folder.model().error());
        color = problem ? palette.error : palette.on_surface_variant;
    }
    const float room = std::max(1.0F, text_right - (bounds.x + kPadding));
    renderer.draw_text(text, bounds.x + kPadding, bounds.y + ((kHeight - kTextSize) / 2.0F) - 2.0F,
                       kTextSize, color, room, ui::Ellipsis::middle);
}

void StatusBar::draw_tooltip(ui::Renderer& renderer, const ui::Rect& window_bounds,
                             const theme::Palette& palette) const {
    if (!tooltip_shown_ || !hovered_) {
        return;
    }
    const std::size_t index = *hovered_;
    const ui::Rect& button = buttons_.at(index);
    if (button.empty()) {
        return;
    }
    const TooltipContent tip = tooltip_for(index);
    if (tip.label.empty()) {
        return;
    }
    const float max_width = window_bounds.width - (2.0F * kTooltipMargin);
    if (max_width <= 2.0F * kTooltipPadX) {
        return;
    }
    const float label_w = text_width(renderer, tip.label, kTextSize);
    const float keys_w = tip.keys.empty() ? 0.0F : text_width(renderer, tip.keys, kTextSize);
    const float natural_w =
        (2.0F * kTooltipPadX) + label_w + (keys_w > 0.0F ? kTooltipKeyGap + keys_w : 0.0F);
    const float width = std::min(natural_w, max_width);
    const float inner = width - (2.0F * kTooltipPadX);
    const bool show_keys = !tip.keys.empty() && keys_w + kTooltipKeyGap < inner;
    float label_limit = 0.0F;
    if (natural_w > max_width) {
        label_limit = show_keys ? inner - kTooltipKeyGap - keys_w : inner;
    }
    const float min_x = window_bounds.x + kTooltipMargin;
    const float max_x = std::max(min_x, window_bounds.right() - kTooltipMargin - width);
    const float x = std::clamp(button.x + ((button.width - width) / 2.0F), min_x, max_x);
    const float y =
        std::max(window_bounds.y + kTooltipMargin, button.y - kTooltipGap - kTooltipHeight);
    const ui::Rect box{x, y, width, kTooltipHeight};
    renderer.draw_shadow({box.x, box.y + 3.0F, box.width, box.height}, ui::Corners::all(6.0F),
                         10.0F, palette.shadow.with_alpha(0.4F));
    renderer.draw_box(box, {.fill = palette.surface_container_highest,
                            .radius = ui::Corners::all(6.0F),
                            .border_width = 1.0F / renderer.scale(),
                            .border = palette.outline_variant});
    const float text_y = box.y + ((kTooltipHeight - kTextSize) / 2.0F) - 2.0F;
    const float drawn_label = renderer.draw_text(tip.label, box.x + kTooltipPadX, text_y, kTextSize,
                                                 palette.on_surface, label_limit);
    if (show_keys) {
        renderer.draw_text(tip.keys, box.x + kTooltipPadX + drawn_label + kTooltipKeyGap, text_y,
                           kTextSize, palette.on_surface_variant);
    }
}

bool StatusBar::clear_tooltip() {
    const bool had = tooltip_shown_;
    if (tooltip_timer_ != 0) {
        loop_.remove(tooltip_timer_);
        tooltip_timer_ = 0;
    }
    tooltip_shown_ = false;
    return had;
}

void StatusBar::hide_tooltip() {
    if (clear_tooltip()) {
        redraw_();
    }
}

void StatusBar::dismiss_tooltip() { static_cast<void>(clear_tooltip()); }

void StatusBar::schedule_tooltip() {
    if (tooltip_timer_ != 0) {
        loop_.remove(tooltip_timer_);
    }
    tooltip_timer_ = loop_.add_timer(kTooltipDelay, std::chrono::milliseconds{0}, [this] {
        tooltip_timer_ = 0;
        if (!hovered_) {
            return;
        }
        tooltip_shown_ = true;
        redraw_();
    });
}

StatusBar::TooltipContent StatusBar::tooltip_for(std::size_t button) const {
    std::string label;
    switch (button) {
        case 0:
            label = core::tr("Columns");
            break;
        case 1:
            label = core::tr("Grid");
            break;
        case 2:
            label = core::tr("Details");
            break;
        case kSplitButton:
            label = split_active_ ? core::tr("Close Split View") : core::tr("Split View");
            break;
        case kSettingsButton:
            label = core::tr("Settings");
            break;
        case kHelpButton:
            label = core::tr("Keyboard Shortcuts");
            break;
        default:
            return {};
    }
    return {.label = std::move(label), .keys = keys_for(kCommands.at(button))};
}

std::string StatusBar::tooltip_text() const {
    if (!tooltip_shown_ || !hovered_) {
        return {};
    }
    const TooltipContent tip = tooltip_for(*hovered_);
    if (tip.label.empty()) {
        return {};
    }
    return tip.keys.empty() ? tip.label : tip.label + "  " + tip.keys;
}

std::optional<std::size_t> StatusBar::button_at(float x, float y) const {
    for (std::size_t i = 0; i < buttons_.size(); ++i) {
        const ui::Rect& button = buttons_.at(i);
        if (!button.empty() && x >= button.x && x < button.right() && y >= button.y &&
            y < button.bottom()) {
            return i;
        }
    }
    return std::nullopt;
}

bool StatusBar::clickable_at(float x, float y) const {
    return button_at(x, y).has_value() || cancel_button_.contains(x, y) ||
           pause_button_.contains(x, y) || transfer_area_.contains(x, y);
}

bool StatusBar::claims(float x, float y) const {
    return !bounds_.empty() && x >= bounds_.x && x < bounds_.right() && y >= bounds_.y &&
           y < bounds_.bottom();
}

void StatusBar::pointer(const ui::PointerEvent& event) {
    using Kind = ui::PointerEvent::Kind;
    const bool inside = event.kind != Kind::leave;
    const bool on_cancel = inside && cancel_button_.contains(event.x, event.y);
    const bool on_pause = inside && pause_button_.contains(event.x, event.y);
    const bool on_transfer = inside && transfer_area_.contains(event.x, event.y);
    const std::optional<std::size_t> over = inside ? button_at(event.x, event.y) : std::nullopt;
    if (on_cancel != cancel_hovered_ || on_pause != pause_hovered_ ||
        on_transfer != transfer_hovered_ || over != hovered_) {
        const bool button_changed = over != hovered_;
        cancel_hovered_ = on_cancel;
        pause_hovered_ = on_pause;
        transfer_hovered_ = on_transfer;
        hovered_ = over;
        if (button_changed) {
            if (!over) {
                static_cast<void>(clear_tooltip());
            } else if (!tooltip_shown_) {
                schedule_tooltip();
            }
        }
        redraw_();
    }
    if (event.kind == Kind::press) {
        hide_tooltip();
    }
    if (event.kind != Kind::press || event.button != ui::PointerButton::left) {
        return;
    }
    if (on_cancel) {
        if (cancel_) {
            cancel_();
        }
        return;
    }
    if (on_pause) {
        if (pause_) {
            pause_();
        }
        return;
    }
    if (on_transfer) {
        if (open_operations_) {
            open_operations_();
        }
        return;
    }
    if (!over) {
        return;
    }
    if (*over == kHelpButton) {
        if (help_) {
            help_();
        }
    } else if (*over == kSplitButton) {
        if (toggle_split_) {
            toggle_split_();
        }
    } else if (*over == kSettingsButton) {
        if (settings_) {
            settings_();
        }
    } else if (choose_view_) {
        choose_view_(*over);
    }
}

}  // namespace nordend::views
