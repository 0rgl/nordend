#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "nordend/core/i18n.hpp"

namespace nordend::core {

enum class ConfigKeyType : std::uint8_t {
    boolean,
    integer,
    floating,
    enumeration,
    string,
    color,
    string_array,
    table_array,
};

enum class ConfigKeyId : std::uint8_t {
    font_family,
    font_monospace,
    font_size,
    pointer_double_click_ms,
    pointer_double_click_distance,
    window_title_bar,
    window_background_opacity,
    window_corner_radius,
    window_activate_existing,
    icon_follow_accent,
    terminal_program,
    terminal_args,
    open_programs,
    view_per_folder,
    view_scrollbar_always_visible,
    view_alternate_rows,
    view_split_view,
    view_open_on_drag,
    syntax_keyword,
    syntax_type,
    syntax_string,
    syntax_number,
    syntax_comment,
    syntax_function,
    syntax_added,
    syntax_removed,
    syntax_background,
    sidebar_tree,
    sidebar_places_order,
    sidebar_places_hidden,
    sidebar_drives_order,
    sidebar_drives_hidden,
    thumbnails_skip,
    thumbnails_skip_removable,
    network_disconnect_on_quit,
    notifications_long_operations,
    render_software,
    action,
    count,  // sentinel: keep last
};

inline constexpr std::size_t kConfigKeyCount = static_cast<std::size_t>(ConfigKeyId::count);

inline constexpr std::array<std::string_view, 2> kTitleBarValues{"integrated", "compositor"};

[[nodiscard]] constexpr bool parse_hex_color(std::string_view text, std::uint32_t& rgb) noexcept {
    if (text.size() != 7 || text.front() != '#') {
        return false;
    }
    std::uint32_t value = 0;
    for (const char c : text.substr(1)) {
        std::uint32_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<std::uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4U) | digit;
    }
    rgb = value;
    return true;
}

struct ConfigKey {
    ConfigKeyId id{ConfigKeyId::font_family};
    std::string_view section;
    std::string_view name;  // empty for top-level table arrays ([[action]])
    ConfigKeyType type{ConfigKeyType::boolean};
    bool live{true};       // false: read at start, takes effect at the next start
    bool scalar{true};     // true: editable in the settings panel and written to settings.toml
    bool optional{false};  // true: unset by default (theme/auto-detect); not written when empty
    std::string_view description;

    // Default value (the member matching type applies; optional/array keys default to unset/empty).
    bool default_bool{false};
    int default_int{0};
    float default_float{0.0F};
    std::string_view default_string;

    // Bounds and UI step for numeric keys, and allowed values for enumeration keys.
    int int_min{0};
    int int_max{0};
    int int_step{0};
    double float_min{0.0};
    double float_max{0.0};
    double float_step{0.0};
    std::span<const std::string_view> enum_values;

    [[nodiscard]] constexpr bool accepts_int(std::int64_t value) const noexcept {
        return type == ConfigKeyType::integer && value >= int_min && value <= int_max;
    }

    [[nodiscard]] constexpr bool accepts_float(double value) const noexcept {
        return type == ConfigKeyType::floating && value >= float_min && value <= float_max;
    }

    [[nodiscard]] constexpr bool accepts_string(std::string_view value) const noexcept {
        return type == ConfigKeyType::string && !value.empty();
    }

    [[nodiscard]] constexpr bool parse_color(std::string_view value,
                                             std::uint32_t& rgb) const noexcept {
        return type == ConfigKeyType::color && parse_hex_color(value, rgb);
    }

    [[nodiscard]] constexpr bool accepts_color(std::string_view value) const noexcept {
        std::uint32_t rgb = 0;
        return parse_color(value, rgb);
    }

    [[nodiscard]] constexpr std::size_t enum_index(std::string_view value) const noexcept {
        if (type != ConfigKeyType::enumeration) {
            return std::string_view::npos;
        }
        std::size_t index = 0;
        for (const std::string_view allowed : enum_values) {
            if (allowed == value) {
                return index;
            }
            ++index;
        }
        return std::string_view::npos;
    }

    [[nodiscard]] constexpr std::string_view enum_value(std::size_t index) const noexcept {
        if (type != ConfigKeyType::enumeration || index >= enum_values.size()) {
            return {};
        }
        return enum_values.subspan(index, 1).front();
    }

    static constexpr ConfigKey make_bool(ConfigKeyId key_id, std::string_view sec,
                                         std::string_view key_name, bool default_value,
                                         bool is_live, std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::boolean;
        key.live = is_live;
        key.scalar = true;
        key.description = desc;
        key.default_bool = default_value;
        return key;
    }

    static constexpr ConfigKey make_int(ConfigKeyId key_id, std::string_view sec,
                                        std::string_view key_name, int default_value, int min_value,
                                        int max_value, int step_value, bool is_live,
                                        std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::integer;
        key.live = is_live;
        key.scalar = true;
        key.description = desc;
        key.default_int = default_value;
        key.int_min = min_value;
        key.int_max = max_value;
        key.int_step = step_value;
        return key;
    }

    static constexpr ConfigKey make_float(ConfigKeyId key_id, std::string_view sec,
                                          std::string_view key_name, float default_value,
                                          double min_value, double max_value, double step_value,
                                          bool is_live, std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::floating;
        key.live = is_live;
        key.scalar = true;
        key.description = desc;
        key.default_float = default_value;
        key.float_min = min_value;
        key.float_max = max_value;
        key.float_step = step_value;
        return key;
    }

    static constexpr ConfigKey make_enum(ConfigKeyId key_id, std::string_view sec,
                                         std::string_view key_name, std::string_view default_value,
                                         std::span<const std::string_view> values, bool is_live,
                                         std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::enumeration;
        key.live = is_live;
        key.scalar = true;
        key.description = desc;
        key.default_string = default_value;
        key.enum_values = values;
        return key;
    }

    static constexpr ConfigKey make_string(ConfigKeyId key_id, std::string_view sec,
                                           std::string_view key_name,
                                           std::string_view default_value, bool is_live,
                                           std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::string;
        key.live = is_live;
        key.scalar = true;
        key.optional = default_value.empty();
        key.description = desc;
        key.default_string = default_value;
        return key;
    }

    static constexpr ConfigKey make_color(ConfigKeyId key_id, std::string_view sec,
                                          std::string_view key_name, bool is_live,
                                          std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::color;
        key.live = is_live;
        key.scalar = true;
        key.optional = true;
        key.description = desc;
        return key;
    }

    static constexpr ConfigKey make_string_array(ConfigKeyId key_id, std::string_view sec,
                                                 std::string_view key_name, bool is_live,
                                                 std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.name = key_name;
        key.type = ConfigKeyType::string_array;
        key.live = is_live;
        key.scalar = false;
        key.description = desc;
        return key;
    }

    static constexpr ConfigKey make_table_array(ConfigKeyId key_id, std::string_view sec,
                                                bool is_live, std::string_view desc) noexcept {
        ConfigKey key;
        key.id = key_id;
        key.section = sec;
        key.type = ConfigKeyType::table_array;
        key.live = is_live;
        key.scalar = false;
        key.description = desc;
        return key;
    }
};

inline constexpr std::array<ConfigKey, kConfigKeyCount> kConfigKeys{
    ConfigKey::make_string(ConfigKeyId::font_family, "font", "family", "sans-serif", false,
                           core::translatable("Interface font family (fontconfig pattern)")),
    ConfigKey::make_string(ConfigKeyId::font_monospace, "font", "monospace", "monospace", false,
                           core::translatable("Monospace font family for text previews")),
    ConfigKey::make_float(ConfigKeyId::font_size, "font", "size", 13.0F, 8.0, 32.0, 0.5, true,
                          core::translatable("Base interface text size in logical pixels")),
    ConfigKey::make_int(ConfigKeyId::pointer_double_click_ms, "pointer", "double_click_ms", 400,
                        100, 2000, 50, true,
                        core::translatable("Maximum time between clicks for a double click (ms)")),
    ConfigKey::make_int(ConfigKeyId::pointer_double_click_distance, "pointer",
                        "double_click_distance", 4, 0, 50, 1, true,
                        core::translatable("Maximum pointer movement for a double click (px)")),
    ConfigKey::make_enum(
        ConfigKeyId::window_title_bar, "window", "title_bar", "integrated", kTitleBarValues, false,
        core::translatable("Window title bar: Nordend's integrated header or the compositor's")),
    ConfigKey::make_float(ConfigKeyId::window_background_opacity, "window", "background_opacity",
                          1.0F, 0.0, 1.0, 0.05, true,
                          core::translatable("Window background opacity (foreground stays solid)")),
    ConfigKey::make_int(
        ConfigKeyId::window_corner_radius, "window", "corner_radius", 12, 0, 24, 1, true,
        core::translatable("Window corner radius in logical pixels (0 for square)")),
    ConfigKey::make_bool(ConfigKeyId::window_activate_existing, "window", "activate_existing",
                         false, false,
                         core::translatable("Focus a running window instead of opening a new one")),
    ConfigKey::make_bool(
        ConfigKeyId::icon_follow_accent, "icon", "follow_accent", true, true,
        core::translatable("Tint the application icon with the desktop accent colour")),
    ConfigKey::make_string(
        ConfigKeyId::terminal_program, "terminal", "program", "", true,
        core::translatable("Terminal emulator for Open in Terminal and terminal apps")),
    ConfigKey::make_string_array(ConfigKeyId::terminal_args, "terminal", "args", true,
                                 "Extra options passed to the terminal before the command"),
    ConfigKey::make_bool(
        ConfigKeyId::open_programs, "open", "programs", true, true,
        core::translatable(
            "Run programs and AppImages on Enter; when off, open them in the default application")),
    ConfigKey::make_bool(
        ConfigKeyId::view_per_folder, "view", "per_folder", false, true,
        core::translatable("Remember view mode and sort order separately per folder")),
    ConfigKey::make_bool(ConfigKeyId::view_scrollbar_always_visible, "view",
                         "scrollbar_always_visible", false, true,
                         core::translatable("Keep scrollbars visible instead of fading them out")),
    ConfigKey::make_bool(ConfigKeyId::view_alternate_rows, "view", "alternate_rows", false, true,
                         core::translatable("Tint every other row in the details view")),
    ConfigKey::make_bool(ConfigKeyId::view_split_view, "view", "split_view", false, true,
                         core::translatable("Open new tabs and windows with two panes")),
    ConfigKey::make_bool(
        ConfigKeyId::view_open_on_drag, "view", "open_on_drag", true, true,
        core::translatable("Open a folder when dragged files rest on it for a second")),
    ConfigKey::make_color(ConfigKeyId::syntax_keyword, "syntax", "keyword", true,
                          core::translatable("Syntax colour for keywords")),
    ConfigKey::make_color(ConfigKeyId::syntax_type, "syntax", "type", true,
                          core::translatable("Syntax colour for types")),
    ConfigKey::make_color(ConfigKeyId::syntax_string, "syntax", "string", true,
                          core::translatable("Syntax colour for strings")),
    ConfigKey::make_color(ConfigKeyId::syntax_number, "syntax", "number", true,
                          core::translatable("Syntax colour for numbers")),
    ConfigKey::make_color(ConfigKeyId::syntax_comment, "syntax", "comment", true,
                          core::translatable("Syntax colour for comments")),
    ConfigKey::make_color(ConfigKeyId::syntax_function, "syntax", "function", true,
                          core::translatable("Syntax colour for functions")),
    ConfigKey::make_color(ConfigKeyId::syntax_added, "syntax", "added", true,
                          core::translatable("Syntax colour for added diff lines")),
    ConfigKey::make_color(ConfigKeyId::syntax_removed, "syntax", "removed", true,
                          core::translatable("Syntax colour for removed diff lines")),
    ConfigKey::make_color(ConfigKeyId::syntax_background, "syntax", "background", true,
                          core::translatable("Background colour for syntax-highlighted code")),
    ConfigKey::make_bool(ConfigKeyId::sidebar_tree, "sidebar", "tree", false, true,
                         core::translatable("Show an expandable folder tree under places")),
    ConfigKey::make_string_array(ConfigKeyId::sidebar_places_order, "sidebar", "places_order", true,
                                 "Order of places listed first in the sidebar"),
    ConfigKey::make_string_array(ConfigKeyId::sidebar_places_hidden, "sidebar", "places_hidden",
                                 true, "Places hidden from the sidebar"),
    ConfigKey::make_string_array(ConfigKeyId::sidebar_drives_order, "sidebar", "drives_order", true,
                                 "Order of drives listed first in the sidebar"),
    ConfigKey::make_string_array(ConfigKeyId::sidebar_drives_hidden, "sidebar", "drives_hidden",
                                 true, "Drives hidden from the sidebar"),
    ConfigKey::make_string_array(ConfigKeyId::thumbnails_skip, "thumbnails", "skip", true,
                                 "Folders whose thumbnails stay in memory only"),
    ConfigKey::make_bool(ConfigKeyId::thumbnails_skip_removable, "thumbnails", "skip_removable",
                         true, true,
                         core::translatable("Keep thumbnails for removable media in memory only")),
    ConfigKey::make_bool(
        ConfigKeyId::network_disconnect_on_quit, "network", "disconnect_on_quit", true, true,
        core::translatable(
            "Disconnect network shares mounted by Nordend when the last window closes")),
    ConfigKey::make_bool(
        ConfigKeyId::notifications_long_operations, "notifications", "long_operations", true, true,
        core::translatable("Show a notification when an operation of 10 seconds or more ends and "
                           "the window is not active")),
    ConfigKey::make_bool(ConfigKeyId::render_software, "render", "software", false, false,
                         core::translatable("Draw on the CPU through Mesa instead of the GPU")),
    ConfigKey::make_table_array(ConfigKeyId::action, "action", true, "Custom context-menu actions"),
};

[[nodiscard]] constexpr const ConfigKey& config_key(ConfigKeyId id) noexcept {
    return kConfigKeys.at(static_cast<std::size_t>(id));
}

[[nodiscard]] constexpr std::size_t config_section_count() noexcept {
    std::size_t sections = 0;
    std::string_view previous;
    for (const ConfigKey& key : kConfigKeys) {
        if (key.section != previous) {
            ++sections;
            previous = key.section;
        }
    }
    return sections;
}

[[nodiscard]] std::span<const ConfigKey> config_keys() noexcept;
[[nodiscard]] const ConfigKey* find_config_key(std::string_view section,
                                               std::string_view name) noexcept;
[[nodiscard]] bool has_config_section(std::string_view section) noexcept;

}  // namespace nordend::core
