#include "nordend/views/settings_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "nordend/core/i18n.hpp"
#include "nordend/views/shortcuts_overlay.hpp"

namespace nordend::views {
namespace {

using core::ConfigKey;
using core::ConfigKeyId;
using core::ConfigKeyType;
using core::SettingValue;

constexpr float kMaxCardWidth = 820.0F;
constexpr float kMargin = 32.0F;
constexpr float kPadding = 28.0F;
constexpr float kTitleSize = 16.0F;
constexpr float kHeadHeight = 44.0F;
constexpr float kGroupSize = 11.0F;
constexpr float kGroupHeight = 30.0F;
constexpr float kGroupGap = 10.0F;
constexpr float kRowHeight = 48.0F;
constexpr float kRowInset = 10.0F;  // the row's highlight reaches this far past the text
constexpr float kNameSize = 13.0F;
constexpr float kHintSize = 11.5F;
constexpr float kDotRoom = 14.0F;  // before the name, for the dot of a key settings.toml sets
constexpr float kControl = 26.0F;  // a control's height, a square button's side
constexpr float kGap = 8.0F;
constexpr float kFieldWidth = 220.0F;
constexpr float kHexWidth = 96.0F;
constexpr float kValueWidth = 72.0F;
constexpr float kSwitchWidth = 36.0F;
constexpr float kSwitchHeight = 20.0F;
constexpr float kSegmentPad = 12.0F;
constexpr float kFilterWidth = 240.0F;
constexpr float kFilterHeight = 28.0F;
constexpr float kProblemHeight = 26.0F;
constexpr float kProblemSize = 12.0F;
constexpr float kFooterHeight = 44.0F;
constexpr float kButtonPad = 12.0F;
constexpr float kIconSize = 16.0F;

const char* label_of(ConfigKeyId id) {
    switch (id) {
        case ConfigKeyId::font_family:
            return core::translatable("Interface font");
        case ConfigKeyId::font_monospace:
            return core::translatable("Monospace font");
        case ConfigKeyId::font_size:
            return core::translatable("Text size");
        case ConfigKeyId::pointer_double_click_ms:
            return core::translatable("Double-click time");
        case ConfigKeyId::pointer_double_click_distance:
            return core::translatable("Double-click distance");
        case ConfigKeyId::window_title_bar:
            return core::translatable("Title bar");
        case ConfigKeyId::window_background_opacity:
            return core::translatable("Background opacity");
        case ConfigKeyId::window_corner_radius:
            return core::translatable("Corner radius");
        case ConfigKeyId::window_activate_existing:
            return core::translatable("Reuse the open window");
        case ConfigKeyId::icon_follow_accent:
            return core::translatable("Icon in the accent colour");
        case ConfigKeyId::terminal_program:
            return core::translatable("Terminal");
        case ConfigKeyId::open_programs:
            return core::translatable("Run programs");
        case ConfigKeyId::view_per_folder:
            return core::translatable("View per folder");
        case ConfigKeyId::view_scrollbar_always_visible:
            return core::translatable("Always show scrollbars");
        case ConfigKeyId::view_alternate_rows:
            return core::translatable("Alternating row colours");
        case ConfigKeyId::view_split_view:
            return core::translatable("Always use split view");
        case ConfigKeyId::view_open_on_drag:
            return core::translatable("Open folders while dragging");
        case ConfigKeyId::syntax_keyword:
            return core::translatable("Keywords");
        case ConfigKeyId::syntax_type:
            return core::translatable("Types");
        case ConfigKeyId::syntax_string:
            return core::translatable("Strings");
        case ConfigKeyId::syntax_number:
            return core::translatable("Numbers");
        case ConfigKeyId::syntax_comment:
            return core::translatable("Comments");
        case ConfigKeyId::syntax_function:
            return core::translatable("Functions");
        case ConfigKeyId::syntax_added:
            return core::translatable("Added lines");
        case ConfigKeyId::syntax_removed:
            return core::translatable("Removed lines");
        case ConfigKeyId::syntax_background:
            return core::translatable("Code background");
        case ConfigKeyId::sidebar_tree:
            return core::translatable("Folder tree");
        case ConfigKeyId::thumbnails_skip_removable:
            return core::translatable("Removable media");
        case ConfigKeyId::network_disconnect_on_quit:
            return core::translatable("Disconnect shares on quit");
        case ConfigKeyId::notifications_long_operations:
            return core::translatable("When a long operation ends");
        case ConfigKeyId::render_software:
            return core::translatable("Software rendering");
        case ConfigKeyId::terminal_args:
        case ConfigKeyId::sidebar_places_order:
        case ConfigKeyId::sidebar_places_hidden:
        case ConfigKeyId::sidebar_drives_order:
        case ConfigKeyId::sidebar_drives_hidden:
        case ConfigKeyId::thumbnails_skip:
        case ConfigKeyId::action:
        case ConfigKeyId::count:
            break;
    }
    return "";
}

const char* section_title(std::string_view section) {
    if (section == "font") {
        return core::translatable("Font");
    }
    if (section == "pointer") {
        return core::translatable("Pointer");
    }
    if (section == "window") {
        return core::translatable("Window");
    }
    if (section == "icon") {
        return core::translatable("Icon");
    }
    if (section == "terminal") {
        return core::translatable("Terminal");
    }
    if (section == "open") {
        return core::translatable("Opening");
    }
    if (section == "view") {
        return core::translatable("View");
    }
    if (section == "syntax") {
        return core::translatable("Code colours");
    }
    if (section == "sidebar") {
        return core::translatable("Sidebar");
    }
    if (section == "thumbnails") {
        return core::translatable("Thumbnails");
    }
    if (section == "network") {
        return core::translatable("Network");
    }
    if (section == "notifications") {
        return core::translatable("Notifications");
    }
    return core::translatable("Rendering");
}

const char* enum_label(std::string_view value) {
    if (value == "compositor") {
        return core::translatable("Compositor");
    }
    return core::translatable("Integrated");
}

// The colour the theme gives a [syntax] key left unset.
ui::Color theme_colour(ConfigKeyId id, const theme::Palette& palette) {
    if (id == ConfigKeyId::syntax_background) {
        return palette.code_background;
    }
    const auto index =
        static_cast<std::size_t>(id) - static_cast<std::size_t>(ConfigKeyId::syntax_keyword);
    return index < palette.syntax.size() ? palette.syntax.at(index) : palette.on_surface_variant;
}

std::string format_value(const ConfigKey& key, const SettingValue& value) {
    switch (key.type) {
        case ConfigKeyType::integer:
            if (key.id == ConfigKeyId::pointer_double_click_ms) {
                return std::format("{} ms", value.int_value);
            }
            return std::format("{} px", value.int_value);
        case ConfigKeyType::floating:
            if (key.id == ConfigKeyId::window_background_opacity) {
                return std::format("{} %", std::lround(value.float_value * 100.0));
            }
            return std::format("{:g} px", value.float_value);
        case ConfigKeyType::color:
            return std::format("#{:06x}", value.color_value);
        case ConfigKeyType::string:
        case ConfigKeyType::enumeration:
            return value.string_value;
        case ConfigKeyType::boolean:
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            break;
    }
    return {};
}

float text_width(ui::Renderer& renderer, std::string_view text, float size) {
    return renderer.fonts().layout(text, size, renderer.scale()).width / renderer.scale();
}

bool plain(const ui::KeyEvent& event) { return event.modifiers == ui::Modifiers{}; }

bool enter(const ui::KeyEvent& event) {
    return event.keysym == XKB_KEY_Return || event.keysym == XKB_KEY_KP_Enter;
}

}  // namespace

SettingsPanel::SettingsPanel(core::EventLoop& loop, std::function<void()> redraw)
    : loop_{loop}, redraw_{std::move(redraw)} {}

SettingsPanel::~SettingsPanel() { loop_.remove(write_timer_); }

void SettingsPanel::set_hooks(SettingsHooks hooks) { hooks_ = std::move(hooks); }

void SettingsPanel::open() {
    if (open_ || !available()) {
        return;
    }
    open_ = true;
    on_rows_ = false;
    build_rows();
    load();
    filter_.set_text({});
    apply_filter();
    redraw_();
}

void SettingsPanel::close() {
    if (!open_) {
        return;
    }
    if (editing_ && !commit_edit()) {
        cancel_edit();
    }
    flush();
    open_ = false;
    base_ = {};
    overlay_.clear();
    problem_ = {};
    problem_in_config_ = false;
    rows_ = {};
    shown_ = {};
    hits_ = {};
    filter_ = ui::TextField{};
    edit_ = ui::TextField{};
    edit_error_ = {};
    hovering_ = false;
    hovered_button_ = 0;
    scroll_bar_.reset();
    redraw_();
}

void SettingsPanel::refresh() {
    if (open_) {
        load();
        redraw_();
    }
}

void SettingsPanel::clear_overrides() {
    if (!open_) {
        return;
    }
    loop_.remove(write_timer_);
    write_timer_ = 0;
    pending_.clear();
    overlay_.clear();
    problem_ = {};
    problem_in_config_ = false;
    cancel_edit();
    redraw_();
}

void SettingsPanel::load() {
    core::SettingsSnapshot snapshot = hooks_.load();
    base_ = std::move(snapshot.base);
    overlay_ = std::move(snapshot.overlay);
    problem_ = std::move(snapshot.problem);
    problem_in_config_ = snapshot.problem_in_config;
    // "settings.toml:1:6: …": the folder is the footer button's.
    if (const std::string folder = hooks_.settings_file.parent_path().string();
        !folder.empty() && problem_.starts_with(folder + '/')) {
        problem_.erase(0, folder.size() + 1);
    }
    if (read_only()) {
        loop_.remove(write_timer_);
        write_timer_ = 0;
        pending_.clear();
        cancel_edit();
    }
}

void SettingsPanel::build_rows() {
    rows_.clear();
    for (const ConfigKey& key : core::kConfigKeys) {
        if (!key.scalar) {
            continue;
        }
        std::string search = upper_case(core::tr(label_of(key.id)));
        search += '\n';
        search += upper_case(core::tr(key.description.data()));
        search += '\n';
        search += upper_case(std::format("{}.{}", key.section, key.name));
        rows_.push_back({.id = key.id, .search = std::move(search)});
    }
}

void SettingsPanel::apply_filter() {
    const std::string needle = upper_case(filter_.text());
    shown_.clear();
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        if (rows_[i].search.contains(needle)) {
            shown_.push_back(i);
        }
    }
    selected_ = 0;
    scroller_.jump_to(0.0F);
}

std::vector<ConfigKeyId> SettingsPanel::shown() const {
    std::vector<ConfigKeyId> ids;
    ids.reserve(shown_.size());
    for (const std::size_t row : shown_) {
        ids.push_back(rows_[row].id);
    }
    return ids;
}

bool SettingsPanel::overridden(ConfigKeyId id) const {
    return overlay_.contains(id) || pending_.contains(id);
}

bool SettingsPanel::value_of(ConfigKeyId id, SettingValue& value) const {
    if (const auto found = pending_.find(id); found != pending_.end()) {
        value = found->second;
        return true;
    }
    if (const SettingValue* set = overlay_.find(id); set != nullptr) {
        value = *set;
        return true;
    }
    return core::current_setting(base_, id, value);
}

float SettingsPanel::row_top(std::size_t index) const {
    float y = 0.0F;
    std::string_view section;
    for (std::size_t i = 0; i < shown_.size(); ++i) {
        const std::string_view current = core::config_key(rows_[shown_[i]].id).section;
        if (current != section) {
            y += (i == 0 ? 0.0F : kGroupGap) + kGroupHeight;
            section = current;
        }
        if (i == index) {
            return y;
        }
        y += kRowHeight;
    }
    return y;
}

float SettingsPanel::content_height() const { return row_top(shown_.size()); }

void SettingsPanel::select(std::size_t shown_index) {
    if (shown_.empty()) {
        return;
    }
    selected_ = std::min(shown_index, shown_.size() - 1);
    pending_scroll_ = true;
    redraw_();
}

void SettingsPanel::scroll_to_selected(Clock::time_point now) {
    pending_scroll_ = false;
    if (shown_.empty() || list_.height <= 0.0F) {
        return;
    }
    const float top = row_top(selected_);
    const float from = scroller_.destination();
    if (top - kGroupHeight < from) {
        scroller_.glide_to(std::max(0.0F, top - kGroupHeight - kGroupGap), now);
    } else if (top + kRowHeight > from + list_.height) {
        scroller_.glide_to(top + kRowHeight - list_.height, now);
    }
}

void SettingsPanel::set(ConfigKeyId id, SettingValue value) {
    if (read_only() || !overlay_.set(id, value)) {
        return;
    }
    pending_.erase(id);
    if (hooks_.set) {
        hooks_.set(id, std::move(value));
    }
}

void SettingsPanel::unset(ConfigKeyId id) {
    if (read_only()) {
        return;
    }
    const bool waiting = pending_.erase(id) > 0;
    if (overlay_.unset(id) && hooks_.unset) {
        hooks_.unset(id);
    } else if (waiting && pending_.empty()) {
        loop_.remove(write_timer_);
        write_timer_ = 0;
    }
}

void SettingsPanel::schedule_write() {
    loop_.remove(write_timer_);
    write_timer_ = loop_.add_timer(kWriteDelay, std::chrono::milliseconds{0}, [this] {
        write_timer_ = 0;
        flush();
        redraw_();
    });
}

void SettingsPanel::flush() {
    loop_.remove(write_timer_);
    write_timer_ = 0;
    std::map<ConfigKeyId, SettingValue> waiting = std::exchange(pending_, {});
    for (auto& [id, value] : waiting) {
        set(id, std::move(value));
    }
}

void SettingsPanel::activate(std::size_t row) {
    if (read_only()) {
        return;
    }
    const ConfigKey& key = core::config_key(rows_[row].id);
    SettingValue value;
    const bool has = value_of(key.id, value);
    switch (key.type) {
        case ConfigKeyType::boolean:
            set(key.id, SettingValue::from_bool(!(has && value.bool_value)));
            break;
        case ConfigKeyType::enumeration: {
            const std::size_t at = has ? key.enum_index(value.string_value) : 0;
            const std::size_t next = at + 1 < key.enum_values.size() ? at + 1 : 0;
            set(key.id, SettingValue::from_enum(std::string{key.enum_value(next)}));
            break;
        }
        case ConfigKeyType::string:
        case ConfigKeyType::color:
            start_edit(row);
            break;
        case ConfigKeyType::integer:
        case ConfigKeyType::floating:
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            break;
    }
    redraw_();
}

void SettingsPanel::step(std::size_t row, int direction) {
    if (read_only()) {
        return;
    }
    const ConfigKey& key = core::config_key(rows_[row].id);
    SettingValue value;
    const bool has = value_of(key.id, value);
    switch (key.type) {
        case ConfigKeyType::boolean:
            if (!has || value.bool_value != (direction > 0)) {
                set(key.id, SettingValue::from_bool(direction > 0));
            }
            break;
        case ConfigKeyType::enumeration: {
            const std::size_t at = has ? key.enum_index(value.string_value) : 0;
            const std::size_t last = key.enum_values.size() - 1;
            const std::size_t next =
                direction > 0 ? std::min(at + 1, last) : std::max(at, std::size_t{1}) - 1;
            if (next != at) {
                set(key.id, SettingValue::from_enum(std::string{key.enum_value(next)}));
            }
            break;
        }
        case ConfigKeyType::integer: {
            const std::int64_t next =
                std::clamp<std::int64_t>(value.int_value + (std::int64_t{direction} * key.int_step),
                                         key.int_min, key.int_max);
            if (next != value.int_value) {
                pending_[key.id] = SettingValue::from_int(next);
                schedule_write();
            }
            break;
        }
        case ConfigKeyType::floating: {
            // On the step's grid, rounded so that 0.05 steps write 0.95, not 0.9500000000000001.
            const double steps = std::round(value.float_value / key.float_step) + direction;
            const double next = std::clamp(std::round(steps * key.float_step * 1e6) / 1e6,
                                           key.float_min, key.float_max);
            if (std::abs(next - value.float_value) > 1e-9) {
                pending_[key.id] = SettingValue::from_float(next);
                schedule_write();
            }
            break;
        }
        case ConfigKeyType::string:
        case ConfigKeyType::color:
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            break;
    }
    redraw_();
}

void SettingsPanel::start_edit(std::size_t row) {
    const ConfigKey& key = core::config_key(rows_[row].id);
    SettingValue value;
    std::string text;
    if (value_of(key.id, value)) {
        text = key.type == ConfigKeyType::color ? format_value(key, value) : value.string_value;
    }
    edit_.set_text(std::move(text));
    edit_.select_all();
    edit_row_ = row;
    edit_error_ = {};
    editing_ = true;
}

bool SettingsPanel::commit_edit() {
    if (!editing_) {
        return true;
    }
    const ConfigKey& key = core::config_key(rows_[edit_row_].id);
    std::string text = edit_.text();
    const auto first = text.find_first_not_of(" \t");
    text = first == std::string::npos
               ? std::string{}
               : text.substr(first, text.find_last_not_of(" \t") - first + 1);
    if (text.empty()) {
        unset(key.id);
        editing_ = false;
        return true;
    }
    SettingValue value;
    if (key.type == ConfigKeyType::color) {
        if (text.front() != '#') {
            text.insert(text.begin(), '#');
        }
        std::uint32_t rgb = 0;
        if (!key.parse_color(text, rgb)) {
            edit_error_ = core::tr("Write a colour as #rrggbb");
            return false;
        }
        value = SettingValue::from_color(rgb);
    } else {
        value = SettingValue::from_string(std::move(text));
        if (!core::validate_setting(key.id, value)) {
            edit_error_ = core::tr("This text cannot be used");
            return false;
        }
    }
    SettingValue shown;
    if (!value_of(key.id, shown) || !(shown == value)) {
        set(key.id, std::move(value));
    }
    editing_ = false;
    return true;
}

void SettingsPanel::cancel_edit() {
    editing_ = false;
    edit_error_ = {};
}

void SettingsPanel::paste(std::string_view text) {
    if (!open_) {
        return;
    }
    // One line: what follows a line break stays out.
    const std::string_view line = text.substr(0, text.find_first_of("\r\n"));
    if (editing_) {
        edit_.insert(line);
        edit_error_ = {};
    } else {
        filter_.insert(line);
        on_rows_ = false;
        apply_filter();
    }
    redraw_();
}

std::string SettingsPanel::cut() {
    std::string text = field().cut();
    if (!editing_ && !text.empty()) {
        on_rows_ = false;
        apply_filter();
    }
    redraw_();
    return text;
}

bool SettingsPanel::key(const ui::KeyEvent& event) {
    if (!open_) {
        return false;
    }
    if (editing_) {
        if (plain(event) && enter(event)) {
            commit_edit();
        } else if (plain(event) && event.keysym == XKB_KEY_Escape) {
            cancel_edit();
        } else if (edit_.key(event)) {
            edit_error_ = {};
        }
        redraw_();
        return true;
    }
    const bool has_row = !shown_.empty();
    const std::size_t row = has_row ? shown_[selected_] : 0;
    // A page: the rows in sight but one.
    const auto page = std::max<std::size_t>(
        1, static_cast<std::size_t>(std::max(0.0F, list_.height - kRowHeight) / kRowHeight));
    if (plain(event)) {
        switch (event.keysym) {
            case XKB_KEY_Escape:
                if (filter_.text().empty()) {
                    close();
                } else {
                    filter_.set_text({});
                    on_rows_ = false;
                    apply_filter();
                    redraw_();
                }
                return true;
            case XKB_KEY_Up:
                on_rows_ = true;
                select(selected_ > 0 ? selected_ - 1 : 0);
                return true;
            case XKB_KEY_Down:
                on_rows_ = true;
                select(selected_ + 1);
                return true;
            case XKB_KEY_Page_Up:
                on_rows_ = true;
                select(selected_ > page ? selected_ - page : 0);
                return true;
            case XKB_KEY_Page_Down:
                on_rows_ = true;
                select(selected_ + page);
                return true;
            case XKB_KEY_Home:
            case XKB_KEY_End:
                if (!on_rows_) {
                    break;  // the caret in the filter
                }
                select(event.keysym == XKB_KEY_Home ? 0 : shown_.size());
                return true;
            case XKB_KEY_Left:
            case XKB_KEY_Right:
                if (!on_rows_ || !has_row) {
                    break;  // the caret in the filter
                }
                step(row, event.keysym == XKB_KEY_Right ? 1 : -1);
                return true;
            case XKB_KEY_space:
                if (!on_rows_ || !has_row) {
                    break;  // typed into the filter
                }
                [[fallthrough]];
            case XKB_KEY_Return:
            case XKB_KEY_KP_Enter:
                if (has_row) {
                    activate(row);
                }
                return true;
            case XKB_KEY_Delete:
                if (!on_rows_ || !has_row) {
                    break;  // a character of the filter
                }
                unset(rows_[row].id);
                redraw_();
                return true;
            default:
                break;
        }
    }
    const std::string before = filter_.text();
    const auto caret = filter_.selection();
    if (filter_.key(event)) {
        redraw_();
    }
    if (filter_.text() != before || filter_.selection() != caret) {
        on_rows_ = false;  // back to the filter (not for Shift or Ctrl alone)
    }
    if (filter_.text() != before) {
        apply_filter();
    }
    return true;
}

const SettingsPanel::Hit* SettingsPanel::hit_at(float x, float y) const {
    if (!list_.contains(x, y)) {
        return nullptr;
    }
    // The controls first: they lie on their row.
    const Hit* row = nullptr;
    for (const Hit& hit : hits_) {
        if (hit.rect.contains(x, y)) {
            if (hit.part != Part::row) {
                return &hit;
            }
            row = &hit;
        }
    }
    return row;
}

int SettingsPanel::button_at(float x, float y) const {
    if (open_button_.contains(x, y)) {
        return 1;
    }
    if (reset_button_.contains(x, y)) {
        return 2;
    }
    return 0;
}

bool SettingsPanel::lit(Part part, std::size_t row, std::size_t index) const {
    return hovering_ && hovered_.part == part && hovered_.row == row && hovered_.index == index;
}

bool SettingsPanel::update_hover(float x, float y) {
    const Hit* hit = scroll_bar_.dragging() ? nullptr : hit_at(x, y);
    const int button = button_at(x, y);
    const bool same = hit != nullptr ? lit(hit->part, hit->row, hit->index) : !hovering_;
    if (same && button == hovered_button_) {
        return false;
    }
    hovering_ = hit != nullptr;
    if (hit != nullptr) {
        hovered_ = *hit;
    }
    hovered_button_ = button;
    return true;
}

ui::Rect SettingsPanel::part_rect(ConfigKeyId id, Part part, std::size_t index) const {
    for (const Hit& hit : hits_) {
        if (rows_[hit.row].id == id && hit.part == part && hit.index == index) {
            return hit.rect;
        }
    }
    return {};
}

void SettingsPanel::press(const Hit& hit, const ui::PointerEvent& event) {
    const auto at = std::ranges::find(shown_, hit.row);
    if (at != shown_.end()) {
        selected_ = static_cast<std::size_t>(at - shown_.begin());
        on_rows_ = true;
    }
    if (editing_ && (hit.part != Part::field || edit_row_ != hit.row) && !commit_edit()) {
        cancel_edit();
    }
    const ConfigKeyId id = rows_[hit.row].id;
    switch (hit.part) {
        case Part::row:
            break;
        case Part::toggle:
            activate(hit.row);
            break;
        case Part::minus:
            step(hit.row, -1);
            break;
        case Part::plus:
            step(hit.row, 1);
            break;
        case Part::segment: {
            const ConfigKey& key = core::config_key(id);
            SettingValue value;
            const bool has = value_of(id, value);
            const std::string_view chosen = key.enum_value(hit.index);
            if (!read_only() && (!has || value.string_value != chosen)) {
                set(id, SettingValue::from_enum(std::string{chosen}));
            }
            break;
        }
        case Part::field:
            if (read_only()) {
                break;
            }
            if (editing_ && edit_row_ == hit.row) {
                edit_.press(event);
            } else {
                start_edit(hit.row);
            }
            break;
        case Part::reset:
            unset(id);
            break;
    }
    redraw_();
}

bool SettingsPanel::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    using Kind = ui::PointerEvent::Kind;
    if (!open_) {
        return false;
    }
    if ((editing_ ? edit_ : filter_).drag(event)) {
        redraw_();
        return true;
    }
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
            redraw_();
            return true;
        case Kind::press: {
            if (!card_.contains(event.x, event.y)) {
                return false;
            }
            if (event.button != ui::PointerButton::left) {
                return true;
            }
            if (scroll_bar_.press(event.x, event.y, scroller_, now)) {
                redraw_();
                return true;
            }
            if (filter_rect_.contains(event.x, event.y)) {
                if (editing_ && !commit_edit()) {
                    cancel_edit();
                }
                filter_.press(event);
                on_rows_ = false;
                redraw_();
                return true;
            }
            if (const int button = button_at(event.x, event.y); button != 0) {
                if (editing_ && !commit_edit()) {
                    cancel_edit();
                }
                if (button == 1 && hooks_.open_file) {
                    hooks_.open_file(problem_file());
                } else if (button == 2 && hooks_.reset_all) {
                    hooks_.reset_all();
                }
                redraw_();
                return true;
            }
            if (const Hit* hit = hit_at(event.x, event.y); hit != nullptr) {
                const Hit taken = *hit;
                press(taken, event);
            } else if (editing_ && !commit_edit()) {
                cancel_edit();
                redraw_();
            }
            return true;
        }
        case Kind::release:
            if (event.button == ui::PointerButton::left && scroll_bar_.release()) {
                scroll_bar_.set_hovered(scroll_bar_.claims(event.x, event.y));
                redraw_();
            }
            return true;
        case Kind::enter:
        case Kind::motion: {
            if (scroll_bar_.drag(event.x, event.y, scroller_)) {
                redraw_();
                return true;
            }
            bool changed = scroll_bar_.set_hovered(scroll_bar_.claims(event.x, event.y));
            changed = update_hover(event.x, event.y) || changed;
            if (changed) {
                redraw_();
            }
            return true;
        }
        case Kind::leave:
            scroll_bar_.release();
            scroll_bar_.set_hovered(false);
            if (hovering_ || hovered_button_ != 0) {
                hovering_ = false;
                hovered_button_ = 0;
            }
            redraw_();
            return true;
    }
    return true;
}

ui::CursorShape SettingsPanel::cursor_at(float x, float y) const {
    using Shape = ui::CursorShape;
    if (!open_ || !card_.contains(x, y)) {
        return Shape::standard;
    }
    if (filter_rect_.contains(x, y)) {
        return Shape::text;
    }
    if (button_at(x, y) != 0) {
        return Shape::pointer;
    }
    const Hit* hit = hit_at(x, y);
    if (hit == nullptr || hit->part == Part::row || read_only()) {
        return Shape::standard;
    }
    return hit->part == Part::field ? Shape::text : Shape::pointer;
}

float SettingsPanel::draw_control(ui::Renderer& renderer, const theme::Palette& palette,
                                  ui::IconSet& icons, std::size_t row, float right, float middle) {
    const ConfigKey& key = core::config_key(rows_[row].id);
    SettingValue value;
    const bool has = value_of(key.id, value);
    const bool locked = read_only();
    const float top = middle - (kControl / 2.0F);
    const ui::Color text = locked ? palette.on_surface_variant : palette.on_surface;
    const auto button = [&](Part part, std::string_view icon, float x, bool enabled) {
        const ui::Rect rect{x, top, kControl, kControl};
        renderer.draw_box(
            rect, {.fill = lit(part, row) && enabled && !locked ? palette.surface_bright
                                                                : palette.surface_container_highest,
                   .radius = ui::Corners::all(6.0F)});
        icons.draw(renderer, icon, x + ((kControl - kIconSize) / 2.0F),
                   top + ((kControl - kIconSize) / 2.0F), kIconSize,
                   enabled && !locked ? palette.on_surface : palette.outline);
        hits_.push_back({.part = part, .row = row, .index = 0, .rect = rect});
    };
    switch (key.type) {
        case ConfigKeyType::boolean: {
            const bool on = has && value.bool_value;
            const ui::Rect track{right - kSwitchWidth, middle - (kSwitchHeight / 2.0F),
                                 kSwitchWidth, kSwitchHeight};
            ui::Color fill = on ? palette.primary : palette.surface_container_highest;
            if (locked) {
                fill = fill.with_alpha(0.5F);
            }
            renderer.draw_box(
                track, {.fill = fill,
                        .radius = ui::Corners::all(kSwitchHeight / 2.0F),
                        .border_width = on ? 0.0F : 1.0F,
                        .border = lit(Part::toggle, row) && !locked ? palette.on_surface_variant
                                                                    : palette.outline});
            const float knob = kSwitchHeight - 6.0F;
            const float knob_x = on ? track.right() - 3.0F - knob : track.x + 3.0F;
            renderer.draw_box({knob_x, track.y + 3.0F, knob, knob},
                              {.fill = on ? palette.on_primary : palette.outline,
                               .radius = ui::Corners::all(knob / 2.0F)});
            hits_.push_back({.part = Part::toggle, .row = row, .index = 0, .rect = track});
            return track.x;
        }
        case ConfigKeyType::integer:
        case ConfigKeyType::floating: {
            const bool at_min = key.type == ConfigKeyType::integer
                                    ? value.int_value <= key.int_min
                                    : value.float_value <= key.float_min + 1e-9;
            const bool at_max = key.type == ConfigKeyType::integer
                                    ? value.int_value >= key.int_max
                                    : value.float_value >= key.float_max - 1e-9;
            const float plus_x = right - kControl;
            const float value_x = plus_x - kValueWidth;
            const float minus_x = value_x - kControl;
            button(Part::minus, "minus", minus_x, !at_min);
            button(Part::plus, "plus", plus_x, !at_max);
            const std::string shown = format_value(key, value);
            const float width = text_width(renderer, shown, kNameSize);
            renderer.draw_text(shown, value_x + ((kValueWidth - width) / 2.0F),
                               middle - (kNameSize / 2.0F) - 2.0F, kNameSize, text, kValueWidth);
            return minus_x;
        }
        case ConfigKeyType::enumeration: {
            float x = right;
            std::vector<std::pair<float, float>> segments(key.enum_values.size());
            for (std::size_t i = key.enum_values.size(); i-- > 0;) {
                const float width =
                    text_width(renderer, core::tr(enum_label(key.enum_value(i))), kNameSize) +
                    (2.0F * kSegmentPad);
                x -= width;
                segments[i] = {x, width};
            }
            renderer.draw_box(
                {x, top, right - x, kControl},
                {.fill = palette.surface_container_highest, .radius = ui::Corners::all(6.0F)});
            const std::size_t chosen = has ? key.enum_index(value.string_value) : 0;
            for (std::size_t i = 0; i < segments.size(); ++i) {
                const ui::Rect rect{segments[i].first, top, segments[i].second, kControl};
                const bool active = i == chosen;
                if (active) {
                    renderer.draw_box(rect, {.fill = locked ? palette.outline : palette.primary,
                                             .radius = ui::Corners::all(6.0F)});
                } else if (lit(Part::segment, row, i) && !locked) {
                    renderer.draw_box(
                        rect, {.fill = palette.surface_bright, .radius = ui::Corners::all(6.0F)});
                }
                renderer.draw_text(core::tr(enum_label(key.enum_value(i))), rect.x + kSegmentPad,
                                   middle - (kNameSize / 2.0F) - 2.0F, kNameSize,
                                   active && !locked ? palette.on_primary : text);
                hits_.push_back({.part = Part::segment, .row = row, .index = i, .rect = rect});
            }
            return x;
        }
        case ConfigKeyType::string:
        case ConfigKeyType::color: {
            const bool colour = key.type == ConfigKeyType::color;
            const float width = colour ? kHexWidth : kFieldWidth;
            const ui::Rect field{right - width, top, width, kControl};
            const bool editing_here = editing_ && edit_row_ == row;
            if (editing_here) {
                edit_.draw(renderer, field, kNameSize,
                           {.background = palette.surface_container_highest,
                            .border = edit_error_.empty() ? palette.primary : palette.error,
                            .text = palette.on_surface,
                            .selection = palette.secondary_container,
                            .caret = palette.on_surface});
            } else {
                renderer.draw_box(
                    field, {.fill = palette.surface_container_highest,
                            .radius = ui::Corners::all(6.0F),
                            .border_width = 1.0F,
                            .border = lit(Part::field, row) && !locked ? palette.outline
                                                                       : palette.outline_variant});
                const float text_x = field.x + ui::TextField::kPadding + 4.0F;
                const float text_y = middle - (kNameSize / 2.0F) - 2.0F;
                const float room = field.width - (2.0F * (ui::TextField::kPadding + 4.0F));
                if (has) {
                    renderer.draw_text(format_value(key, value), text_x, text_y, kNameSize, text,
                                       room);
                } else {
                    renderer.draw_text(colour ? core::tr("Theme") : core::tr("Automatic"), text_x,
                                       text_y, kNameSize, palette.on_surface_variant, room);
                }
            }
            hits_.push_back({.part = Part::field, .row = row, .index = 0, .rect = field});
            if (!colour) {
                return field.x;
            }
            const ui::Rect swatch{field.x - kGap - kControl, top, kControl, kControl};
            renderer.draw_box(swatch, {.fill = has ? ui::Color::rgb(value.color_value)
                                                   : theme_colour(key.id, palette),
                                       .radius = ui::Corners::all(6.0F),
                                       .border_width = 1.0F,
                                       .border = palette.outline_variant});
            return swatch.x;
        }
        case ConfigKeyType::string_array:
        case ConfigKeyType::table_array:
            break;
    }
    return right;
}

void SettingsPanel::draw_row(ui::Renderer& renderer, const theme::Palette& palette,
                             ui::IconSet& icons, std::size_t row, const ui::Rect& rect,
                             bool lit_row) {
    const ConfigKey& key = core::config_key(rows_[row].id);
    if (lit_row) {
        renderer.draw_box(rect, {.fill = palette.surface_container_highest.with_alpha(0.6F),
                                 .radius = ui::Corners::all(8.0F)});
    }
    hits_.push_back({.part = Part::row, .row = row, .index = 0, .rect = rect});
    const float middle = rect.y + (rect.height / 2.0F);
    float right = draw_control(renderer, palette, icons, row, rect.right() - kRowInset, middle);
    const bool set_here = overridden(key.id);
    if (set_here) {
        const ui::Rect reset{right - kGap - kControl, middle - (kControl / 2.0F), kControl,
                             kControl};
        const bool hot = lit(Part::reset, row) && !read_only();
        if (hot) {
            renderer.draw_box(reset, {.fill = palette.surface_container_highest,
                                      .radius = ui::Corners::all(6.0F)});
        }
        icons.draw(renderer, "arrow-back-up", reset.x + ((kControl - kIconSize) / 2.0F),
                   reset.y + ((kControl - kIconSize) / 2.0F), kIconSize,
                   hot ? palette.on_surface : palette.on_surface_variant);
        hits_.push_back({.part = Part::reset, .row = row, .index = 0, .rect = reset});
        right = reset.x;
    }
    const float text_x = rect.x + kRowInset + kDotRoom;
    const float room = std::max(1.0F, right - kGap - text_x);
    const float name_y = rect.y + 7.0F;
    if (set_here) {
        renderer.draw_box({rect.x + kRowInset + 2.0F, name_y + 6.0F, 6.0F, 6.0F},
                          {.fill = palette.primary, .radius = ui::Corners::all(3.0F)});
    }
    const float name_width = renderer.draw_text(core::tr(label_of(key.id)), text_x, name_y,
                                                kNameSize, palette.on_surface, room);
    if (!key.live && name_width + kGap < room) {
        renderer.draw_text(core::tr("after restart"), text_x + name_width + kGap, name_y + 1.5F,
                           kHintSize, palette.tertiary, room - name_width - kGap);
    }
    // Under the name: what the key does, or why the text being edited cannot be used.
    const bool refused = editing_ && edit_row_ == row && !edit_error_.empty();
    renderer.draw_text(refused ? std::string_view{edit_error_}
                               : std::string_view{core::tr(key.description.data())},
                       text_x, rect.y + 26.0F, kHintSize,
                       refused ? palette.error : palette.on_surface_variant, room);
}

void SettingsPanel::draw(ui::Renderer& renderer, const ui::Rect& bounds,
                         const theme::Palette& palette, ui::IconSet& icons, Clock::time_point now) {
    if (!open_) {
        return;
    }
    hits_.clear();
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.55F));
    const float width = std::min(kMaxCardWidth, bounds.width - (2.0F * kMargin));
    const float problem = problem_.empty() ? 0.0F : kProblemHeight;
    // Every row's height, filtered or not: the card keeps its size while the filter changes.
    const float all =
        (static_cast<float>(rows_.size()) * kRowHeight) +
        (static_cast<float>(core::config_section_count()) * (kGroupHeight + kGroupGap));
    const float height = std::min(bounds.height - (2.0F * kMargin),
                                  kHeadHeight + problem + all + kFooterHeight + (2.0F * kPadding));
    if (width <= 0.0F || height <= 0.0F) {
        card_ = {};
        return;
    }
    card_ = {bounds.x + ((bounds.width - width) / 2.0F),
             bounds.y + ((bounds.height - height) / 2.0F), width, height};
    renderer.draw_shadow({card_.x, card_.y + 6.0F, card_.width, card_.height},
                         ui::Corners::all(14.0F), 18.0F, palette.shadow.with_alpha(0.6F));
    renderer.draw_box(card_, {.fill = palette.surface_container_high,
                              .radius = ui::Corners::all(14.0F),
                              .border_width = 1.0F,
                              .border = palette.outline_variant});
    renderer.push_clip(card_);
    const float left = card_.x + kPadding;
    const float inner = width - (2.0F * kPadding);
    renderer.draw_text(core::tr("Settings"), left, card_.y + kPadding, kTitleSize,
                       palette.on_surface);

    const float filter_width = std::min(kFilterWidth, inner / 2.0F);
    filter_rect_ = {card_.right() - kPadding - filter_width, card_.y + kPadding - 6.0F,
                    filter_width, kFilterHeight};
    filter_.draw(
        renderer, filter_rect_, kNameSize,
        {.background = palette.surface_container_highest,
         .border = editing_ ? palette.outline_variant : palette.primary,
         .text = palette.on_surface,
         .selection = palette.secondary_container,
         .caret = editing_ || on_rows_ ? palette.on_surface.with_alpha(0.3F) : palette.on_surface});
    if (filter_.text().empty()) {
        renderer.draw_text(core::tr("Search"), filter_rect_.x + ui::TextField::kPadding + 6.0F,
                           filter_rect_.y + ((kFilterHeight - kNameSize) / 2.0F) - 2.0F, kNameSize,
                           palette.on_surface_variant,
                           filter_rect_.width - (2.0F * ui::TextField::kPadding) - 6.0F);
    }

    float top = card_.y + kPadding + kHeadHeight;
    if (!problem_.empty()) {
        renderer.draw_text(problem_, left, top, kProblemSize, palette.error, inner);
        top += kProblemHeight;
    }
    const float footer = card_.bottom() - kPadding - kFooterHeight;
    list_ = {card_.x, top, width, std::max(0.0F, footer - top)};
    scroller_.set_extent(content_height(), list_.height);
    if (pending_scroll_) {
        scroll_to_selected(now);
    }
    scroller_.advance(now);
    const float offset = scroller_.offset();
    renderer.push_clip(list_);
    std::string_view section;
    float y = list_.y - offset;
    for (std::size_t i = 0; i < shown_.size(); ++i) {
        const std::size_t row = shown_[i];
        const std::string_view current = core::config_key(rows_[row].id).section;
        if (current != section) {
            y += i == 0 ? 0.0F : kGroupGap;
            section = current;
            if (y + kGroupHeight >= list_.y && y <= list_.bottom()) {
                renderer.fill_rect({left, y, inner, 1.0F / renderer.scale()},
                                   palette.outline_variant);
                renderer.draw_text(upper_case(core::tr(section_title(current))), left, y + 10.0F,
                                   kGroupSize, palette.on_surface_variant);
            }
            y += kGroupHeight;
        }
        const ui::Rect rect{left - kRowInset, y, inner + (2.0F * kRowInset), kRowHeight};
        if (rect.bottom() >= list_.y && rect.y <= list_.bottom()) {
            const bool lit_row = i == selected_ || (hovering_ && hovered_.row == row);
            draw_row(renderer, palette, icons, row, rect, lit_row);
        }
        y += kRowHeight;
    }
    if (shown_.empty()) {
        renderer.draw_text(core::tr("No matches"), left, list_.y + 8.0F, kNameSize,
                           palette.outline);
    }
    renderer.pop_clip();
    scroll_bar_.place(list_, scroller_, now);
    scroll_bar_.draw(renderer, palette);

    renderer.fill_rect({left, footer, inner, 1.0F / renderer.scale()}, palette.outline_variant);
    const float button_y = footer + ((kFooterHeight - kControl) / 2.0F) + 4.0F;
    const auto footer_button = [&](std::string_view label, float x, int which) {
        const float label_width = text_width(renderer, label, kNameSize);
        const ui::Rect rect{x, button_y, label_width + (2.0F * kButtonPad), kControl};
        if (hovered_button_ == which) {
            renderer.draw_box(rect, {.fill = palette.surface_container_highest,
                                     .radius = ui::Corners::all(6.0F)});
        }
        renderer.draw_text(label, rect.x + kButtonPad,
                           rect.y + ((kControl - kNameSize) / 2.0F) - 2.0F, kNameSize,
                           palette.primary);
        return rect;
    };
    open_button_ =
        footer_button(problem_file() == hooks_.settings_file ? core::tr("Open settings.toml")
                                                             : core::tr("Open config.toml"),
                      left - kButtonPad, 1);
    const std::string reset_label = core::tr("Reset all");
    const float reset_width = text_width(renderer, reset_label, kNameSize) + (2.0F * kButtonPad);
    reset_button_ =
        footer_button(reset_label, card_.right() - kPadding + kButtonPad - reset_width, 2);
    renderer.pop_clip();
}

}  // namespace nordend::views
