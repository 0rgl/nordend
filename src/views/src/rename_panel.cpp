#include "nordend/views/rename_panel.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "draw_helpers.hpp"
#include "nordend/core/i18n.hpp"

namespace nordend::views {
namespace {

constexpr float kWidth = 760.0F;
constexpr float kMargin = 24.0F;
constexpr float kPadding = 20.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kTextSize = 13.0F;
constexpr float kFieldHeight = 28.0F;
constexpr float kRowGap = 8.0F;
constexpr float kLabelGap = 12.0F;
constexpr float kPillHeight = 26.0F;
constexpr float kPillGap = 6.0F;
constexpr float kNumberWidth = 64.0F;
constexpr float kLineHeight = 22.0F;
constexpr std::size_t kVisibleLines = 12;
constexpr float kButtonHeight = 32.0F;

// A whole number in text; nullopt for anything else.
std::optional<std::int64_t> whole(std::string_view text) {
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

float width_of(ui::Renderer& renderer, std::string_view text, float size) {
    return renderer.fonts().layout(text, size, renderer.scale()).width / renderer.scale();
}

// The lines of the list: each item, and under it what is in its way.
std::size_t lines_of(const fs::RenamePlan& plan) {
    if (!plan.error.empty()) {
        return 1;
    }
    std::size_t lines = 0;
    for (const fs::PlannedRename& item : plan.items) {
        lines += item.problem.empty() ? std::size_t{1} : std::size_t{2};
    }
    return lines;
}

}  // namespace

RenamePanel::RenamePanel(core::WorkerPool& pool, std::function<void()> redraw)
    : pool_{pool}, redraw_{std::move(redraw)} {
    at(Field::start).set_text("1");
    at(Field::step).set_text("1");
    at(Field::digits).set_text("1");
}

RenamePanel::~RenamePanel() { *alive_ = false; }

void RenamePanel::open(std::vector<fs::RenameItem> items, std::vector<std::string> entries,
                       Rename rename) {
    items_ = std::make_shared<const std::vector<fs::RenameItem>>(std::move(items));
    entries_ = std::make_shared<const std::vector<std::string>>(std::move(entries));
    rename_ = std::move(rename);
    plan_ = {};
    first_row_ = 0;
    hovered_.reset();
    focus(Field::find);  // the rules stay as they were last time, ready to use again
    replan();
}

void RenamePanel::close() {
    if (!is_open()) {
        return;
    }
    rename_ = nullptr;
    rename_when_planned_ = false;
    planning_.cancel();
    items_.reset();
    entries_.reset();
    plan_ = {};
    planned_ = ++asked_;  // a plan still on its way is not wanted
    end_field_drag();
    redraw_();
}

void RenamePanel::focus(Field field) {
    focus_ = field;
    at(focus_).select_all();
    redraw_();
}

fs::RenameRules RenamePanel::rules() const {
    fs::RenameRules rules;
    rules.find = at(Field::find).text();
    rules.replace = at(Field::replace).text();
    rules.regex = regex_;
    rules.ignore_case = !match_case_;
    rules.part = part_;
    rules.numbering = at(Field::numbering).text();
    rules.start = whole(at(Field::start).text()).value_or(1);
    rules.step = whole(at(Field::step).text()).value_or(1);
    rules.padding = static_cast<int>(
        std::clamp<std::int64_t>(whole(at(Field::digits).text()).value_or(1), 0, 9));
    return rules;
}

void RenamePanel::replan() {
    if (!is_open()) {
        return;
    }
    const std::uint64_t asked = ++asked_;
    planning_.cancel();  // not run if not started; its result never wanted
    if (!at(Field::numbering).text().empty()) {
        for (const Field field : {Field::start, Field::step, Field::digits}) {
            const std::string& text = at(field).text();
            if (!whole(text)) {
                plan_ = {.items = {}, .error = core::trf("“{}” is not a whole number", text)};
                planned_ = asked;
                redraw_();
                return;
            }
        }
    }
    planning_ = pool_.submit(
        core::Priority::visible,
        [items = items_, entries = entries_, rules = rules()](const core::CancelToken& /*token*/) {
            return fs::plan_renames(*items, rules, *entries);
        },
        [this, alive = alive_, asked](const fs::RenamePlan& plan) {
            if (!*alive || asked != asked_) {
                return;  // a later one is on its way
            }
            plan_ = plan;
            planned_ = asked;
            scroll(0);  // a shorter list shows its end, not empty rows
            if (std::exchange(rename_when_planned_, false)) {
                apply();
            }
        });
}

void RenamePanel::toggle(Button button) {
    using Part = fs::RenameRules::Part;
    switch (button) {
        case Button::regex:
            regex_ = !regex_;
            break;
        case Button::match_case:
            match_case_ = !match_case_;
            break;
        case Button::name:
            part_ = Part::name;
            break;
        case Button::extension:
            part_ = Part::extension;
            break;
        case Button::both:
            part_ = Part::both;
            break;
        case Button::before:
            at(Field::numbering).set_text("{n} {name}");
            break;
        case Button::after:
            at(Field::numbering).set_text("{name} {n}");
            break;
        case Button::only:
            at(Field::numbering).set_text("{n}");
            break;
        case Button::cancel:
            close();
            return;
        case Button::rename:
            apply();
            return;
    }
    replan();
    redraw_();
}

void RenamePanel::apply() {
    if (planning()) {
        rename_when_planned_ = true;  // once the plan for what was typed is there, if it can
        return;
    }
    if (!ready()) {
        return;
    }
    std::vector<fs::NameChange> changes;
    for (const fs::PlannedRename& item : plan_.items) {
        if (item.to != item.from) {
            changes.push_back({.from = item.from, .to = item.to});
        }
    }
    const Rename rename = rename_;
    close();
    rename(std::move(changes));
}

bool RenamePanel::key(const ui::KeyEvent& event) {
    if (!is_open()) {
        return false;
    }
    const ui::Modifiers none{};
    const ui::Modifiers shift{.shift = true};
    const ui::Modifiers alt{.alt = true};
    switch (event.keysym) {
        case XKB_KEY_Escape:
            close();
            return true;
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:
            apply();
            return true;
        case XKB_KEY_Tab:
        case XKB_KEY_ISO_Left_Tab: {
            const bool back = event.keysym == XKB_KEY_ISO_Left_Tab || event.modifiers == shift;
            const auto now = static_cast<std::size_t>(focus_);
            focus(static_cast<Field>((now + (back ? kFields - 1 : 1)) % kFields));
            return true;
        }
        case XKB_KEY_Page_Up:
        case XKB_KEY_Page_Down:
            if (event.modifiers == none) {
                const auto page = static_cast<std::ptrdiff_t>(kVisibleLines - 1);
                scroll(event.keysym == XKB_KEY_Page_Up ? -page : page);
                return true;
            }
            break;
        default:
            break;
    }
    if (event.modifiers == alt) {
        switch (event.keysym) {
            case XKB_KEY_r:
                toggle(Button::regex);
                return true;
            case XKB_KEY_c:
                toggle(Button::match_case);
                return true;
            case XKB_KEY_n:
                toggle(Button::name);
                return true;
            case XKB_KEY_e:
                toggle(Button::extension);
                return true;
            case XKB_KEY_b:
                toggle(Button::both);
                return true;
            default:
                return true;
        }
    }
    ui::TextField& field = at(focus_);
    const std::string before = field.text();
    if (field.key(event)) {
        if (field.text() != before) {
            rename_when_planned_ = false;
            replan();
        }
        redraw_();
    }
    return true;
}

std::string RenamePanel::cut() {
    std::string text = at(focus_).cut();
    if (!text.empty()) {
        replan();
        redraw_();
    }
    return text;
}

void RenamePanel::paste(std::string_view text) {
    // One line: a name has no line break.
    const std::string_view line = text.substr(0, text.find_first_of("\r\n"));
    if (!is_open() || line.empty()) {
        return;
    }
    at(focus_).insert(line);
    replan();
    redraw_();
}

void RenamePanel::end_field_drag() {
    for (ui::TextField& field : fields_) {
        field.end_drag();
    }
}

void RenamePanel::scroll(std::ptrdiff_t rows) {
    const std::size_t lines = lines_of(plan_);
    const std::size_t last = lines > kVisibleLines ? lines - kVisibleLines : 0;
    const auto moved = static_cast<std::ptrdiff_t>(first_row_) + rows;
    first_row_ = std::min(static_cast<std::size_t>(std::max<std::ptrdiff_t>(moved, 0)), last);
    redraw_();
}

std::size_t RenamePanel::list_rows() const {
    return std::min(std::max(lines_of(plan_), std::size_t{1}), kVisibleLines);
}

std::optional<RenamePanel::Button> RenamePanel::button_at(float x, float y) const {
    for (const auto& [button, rect] : buttons_) {
        if (rect.contains(x, y)) {
            return button;
        }
    }
    return std::nullopt;
}

bool RenamePanel::clickable_at(float x, float y) const {
    return is_open() && button_at(x, y).has_value();
}

bool RenamePanel::editable_at(float x, float y) const {
    return is_open() && std::ranges::any_of(fields_, [x, y](const ui::TextField& field) {
               return field.bounds().contains(x, y);
           });
}

void RenamePanel::pointer(const ui::PointerEvent& event) {
    using Kind = ui::PointerEvent::Kind;
    if (!is_open()) {
        return;
    }
    if (at(focus_).drag(event)) {
        redraw_();
        return;
    }
    switch (event.kind) {
        case Kind::leave:
            hovered_.reset();
            redraw_();
            return;
        case Kind::scroll:
            if (list_.contains(event.x, event.y)) {
                scroll_rest_ +=
                    event.wheel_y != 0.0F ? event.wheel_y * 3.0F : event.scroll_y / kLineHeight;
                const float rows = std::trunc(scroll_rest_);
                scroll_rest_ -= rows;
                scroll(static_cast<std::ptrdiff_t>(rows));
            }
            return;
        case Kind::motion:
            if (const std::optional<Button> under = button_at(event.x, event.y);
                under != hovered_) {
                hovered_ = under;
                redraw_();
            }
            return;
        case Kind::press:
            if (event.button != ui::PointerButton::left) {
                return;
            }
            for (std::size_t i = 0; i < kFields; ++i) {
                if (fields_.at(i).bounds().contains(event.x, event.y)) {
                    focus_ = static_cast<Field>(i);
                    fields_.at(i).press(event);
                    redraw_();
                    return;
                }
            }
            if (const std::optional<Button> button = button_at(event.x, event.y)) {
                toggle(*button);
            }
            return;
        case Kind::enter:
        case Kind::release:
            return;
    }
}

void RenamePanel::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                       const theme::Palette& palette) {
    if (!is_open()) {
        return;
    }
    buttons_.clear();
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.55F));
    const float width = std::min(kWidth, bounds.width - (2.0F * kMargin));
    const float fields_height = (4.0F * (kFieldHeight + kRowGap)) + kFieldHeight;
    const float list_height = static_cast<float>(list_rows()) * kLineHeight;
    const float height =
        kPadding + 30.0F + fields_height + 16.0F + list_height + 16.0F + kButtonHeight + kPadding;
    card_ = {bounds.x + ((bounds.width - width) / 2.0F),
             bounds.y + std::max(kMargin, (bounds.height - height) / 2.0F), width, height};
    renderer.draw_box(card_, {.fill = palette.surface_container_high,
                              .radius = ui::Corners::all(14.0F),
                              .border_width = 1.0F,
                              .border = palette.outline_variant});
    renderer.push_clip(card_);
    const float left = card_.x + kPadding;
    const float right = card_.right() - kPadding;
    float y = card_.y + kPadding;
    const std::size_t count = items_ ? items_->size() : 0;
    renderer.draw_text(core::trnf("Rename {} Item", "Rename {} Items", count, count), left, y,
                       kTitleSize, palette.on_surface, right - left);
    y += 30.0F;

    // The labels' column, as wide as the widest of them.
    const std::array<std::string_view, 4> labels{
        core::trc("batch rename", "Find"), core::trc("batch rename", "Replace"),
        core::trc("batch rename", "In"), core::trc("batch rename", "Number")};
    float label_width = 0.0F;
    for (const std::string_view label : labels) {
        label_width = std::max(label_width, width_of(renderer, label, kTextSize));
    }
    const float column = left + label_width + kLabelGap;
    const auto label = [&](std::string_view text, float x, float row) {
        renderer.draw_text(text, x, row + ((kFieldHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                           palette.on_surface_variant);
    };
    const auto field = [&](Field which, const ui::Rect& rect) {
        at(which).draw(
            renderer, rect, kTextSize,
            {.background = palette.surface_container_highest,
             .border = focus_ == which ? palette.primary : palette.outline_variant,
             .text = palette.on_surface,
             .selection = palette.secondary_container,
             .caret = focus_ == which ? palette.on_surface : palette.on_surface.with_alpha(0.0F)});
    };
    // A small button at x on row, active or not; its right edge.
    const auto pill = [&](Button button, std::string_view text, float x, float row, bool active) {
        const float pill_width = width_of(renderer, text, kTextSize) + 20.0F;
        const ui::Rect rect{x, row + ((kFieldHeight - kPillHeight) / 2.0F), pill_width,
                            kPillHeight};
        ui::Color fill = active ? palette.primary : palette.surface_container_highest;
        if (hovered_ == button && !active) {
            fill = palette.surface_bright;
        }
        renderer.draw_box(rect, {.fill = fill, .radius = ui::Corners::all(7.0F)});
        renderer.draw_text(text, rect.x + 10.0F, rect.y + ((kPillHeight - kTextSize) / 2.0F) - 2.0F,
                           kTextSize, active ? palette.on_primary : palette.on_surface);
        buttons_.emplace_back(button, rect);
        return rect.right();
    };
    const auto pills_width = [&](std::initializer_list<std::string_view> texts) {
        float total = 0.0F;
        for (const std::string_view text : texts) {
            total += width_of(renderer, text, kTextSize) + 20.0F + kPillGap;
        }
        return total;
    };

    // Find, with the regular expression and case toggles at its right.
    const float toggles = pills_width({".*", "Aa"});
    label(labels[0], left, y);
    field(Field::find, {column, y, right - column - toggles, kFieldHeight});
    float x = right - toggles + kPillGap;
    x = pill(Button::regex, ".*", x, y, regex_) + kPillGap;
    pill(Button::match_case, "Aa", x, y, match_case_);
    y += kFieldHeight + kRowGap;

    label(labels[1], left, y);
    field(Field::replace, {column, y, right - column - toggles, kFieldHeight});
    y += kFieldHeight + kRowGap;

    using Part = fs::RenameRules::Part;
    label(labels[2], left, y);
    x = column;
    x = pill(Button::name, core::trc("batch rename", "Name"), x, y, part_ == Part::name) + kPillGap;
    x = pill(Button::extension, core::trc("batch rename", "Extension"), x, y,
             part_ == Part::extension) +
        kPillGap;
    pill(Button::both, core::trc("batch rename", "Both"), x, y, part_ == Part::both);
    y += kFieldHeight + kRowGap;

    // The numbering's template, with ready ones at its right.
    const std::string_view before = core::trc("batch rename", "Before");
    const std::string_view after = core::trc("batch rename", "After");
    const std::string_view only = core::trc("batch rename", "Only");
    const float presets = pills_width({before, after, only});
    label(labels[3], left, y);
    field(Field::numbering, {column, y, right - column - presets, kFieldHeight});
    if (at(Field::numbering).text().empty() && focus_ != Field::numbering) {
        renderer.draw_text(core::tr("{n} the number, {name} the name"),
                           column + ui::TextField::kPadding + 4.0F,
                           y + ((kFieldHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                           palette.on_surface_variant, right - column - presets - 12.0F);
    }
    x = right - presets + kPillGap;
    x = pill(Button::before, before, x, y, false) + kPillGap;
    x = pill(Button::after, after, x, y, false) + kPillGap;
    pill(Button::only, only, x, y, false);
    y += kFieldHeight + kRowGap;

    x = column;
    for (const auto& [which, text] :
         {std::pair{Field::start, core::trc("batch rename", "Start")},
          std::pair{Field::step, core::trc("batch rename", "Step")},
          std::pair{Field::digits, core::trc("batch rename", "Digits")}}) {
        label(text, x, y);
        x += width_of(renderer, text, kTextSize) + 8.0F;
        field(which, {x, y, kNumberWidth, kFieldHeight});
        x += kNumberWidth + 18.0F;
    }
    y += kFieldHeight + 16.0F;

    // The list: each old name and its new one, and what is in the way.
    renderer.fill_rect({card_.x, y - 8.0F, card_.width, 1.0F}, palette.outline_variant);
    list_ = {card_.x, y, card_.width, list_height};
    renderer.push_clip(list_);
    const float half = (right - left - 30.0F) / 2.0F;
    float line_y = y;
    const auto text_y = [](float row) { return row + ((kLineHeight - kTextSize) / 2.0F) - 2.0F; };
    if (!plan_.error.empty()) {
        renderer.draw_text(plan_.error, left, text_y(line_y), kTextSize, palette.error,
                           right - left);
    } else {
        std::size_t line = 0;
        for (const fs::PlannedRename& item : plan_.items) {
            const std::size_t lines = item.problem.empty() ? std::size_t{1} : std::size_t{2};
            if (line + lines <= first_row_) {
                line += lines;
                continue;
            }
            if (line_y >= list_.bottom()) {
                break;
            }
            const bool changes = item.to != item.from;
            if (line >= first_row_) {
                renderer.draw_text(last_part(item.from), left, text_y(line_y), kTextSize,
                                   changes ? palette.on_surface : palette.on_surface_variant, half,
                                   ui::Ellipsis::middle);
                renderer.draw_text("→", left + half + 8.0F, text_y(line_y), kTextSize,
                                   palette.on_surface_variant);
                std::string sidecars;
                if (!item.sidecars.empty()) {
                    sidecars = core::trnf("+{} sidecar", "+{} sidecars", item.sidecars.size(),
                                          item.sidecars.size());
                }
                const float sidecars_width =
                    sidecars.empty() ? 0.0F : width_of(renderer, sidecars, kTextSize) + 12.0F;
                const float to_x = left + half + 30.0F;
                renderer.draw_text(
                    last_part(item.to), to_x, text_y(line_y), kTextSize,
                    item.problem.empty() && changes ? palette.primary : palette.on_surface_variant,
                    right - to_x - sidecars_width, ui::Ellipsis::middle);
                if (!sidecars.empty()) {
                    renderer.draw_text(sidecars, right - sidecars_width + 12.0F, text_y(line_y),
                                       kTextSize, palette.on_surface_variant);
                }
                line_y += kLineHeight;
            }
            if (!item.problem.empty()) {
                renderer.draw_text(item.problem, left + 16.0F, text_y(line_y), kTextSize,
                                   palette.error, right - left - 16.0F);
                line_y += kLineHeight;
            }
            line += lines;
        }
    }
    renderer.pop_clip();
    y += list_height + 16.0F;
    renderer.fill_rect({card_.x, y - 8.0F, card_.width, 1.0F}, palette.outline_variant);

    // What would happen, and the buttons.
    std::size_t renamed = 0;
    std::size_t problems = 0;
    for (const fs::PlannedRename& item : plan_.items) {
        if (!item.problem.empty()) {
            ++problems;
        } else if (item.to != item.from) {
            ++renamed;
        }
    }
    std::string summary;
    if (plan_.error.empty()) {
        summary = renamed == 0 && problems == 0
                      ? std::string{core::tr("Nothing changes")}
                      : core::trnf("{} to rename", "{} to rename", renamed, renamed);
        if (problems > 0) {
            summary = core::trf("{} · {}", summary,
                                core::trnf("{} problem", "{} problems", problems, problems));
        }
    }
    const std::string_view cancel = core::tr("Cancel");
    const std::string_view rename = core::tr("Rename");
    const float cancel_width = width_of(renderer, cancel, kTextSize) + 32.0F;
    const float rename_width = width_of(renderer, rename, kTextSize) + 32.0F;
    const ui::Rect rename_rect{right - rename_width, y, rename_width, kButtonHeight};
    const ui::Rect cancel_rect{rename_rect.x - 8.0F - cancel_width, y, cancel_width, kButtonHeight};
    renderer.draw_text(summary, left, y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                       problems > 0 ? palette.error : palette.on_surface_variant,
                       cancel_rect.x - left - 12.0F);
    renderer.draw_box(cancel_rect,
                      {.fill = hovered_ == Button::cancel ? palette.surface_bright
                                                          : palette.surface_container_highest,
                       .radius = ui::Corners::all(8.0F)});
    renderer.draw_text(cancel, cancel_rect.x + 16.0F,
                       y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                       palette.on_surface);
    buttons_.emplace_back(Button::cancel, cancel_rect);
    const bool usable = ready();
    ui::Color fill = usable ? palette.primary : palette.surface_container_highest;
    if (usable && hovered_ == Button::rename) {
        fill = palette.primary_container;
    }
    renderer.draw_box(rename_rect, {.fill = fill, .radius = ui::Corners::all(8.0F)});
    renderer.draw_text(rename, rename_rect.x + 16.0F,
                       y + ((kButtonHeight - kTextSize) / 2.0F) - 2.0F, kTextSize,
                       usable ? palette.on_primary : palette.outline);
    buttons_.emplace_back(Button::rename, rename_rect);
    renderer.pop_clip();
}

}  // namespace nordend::views
