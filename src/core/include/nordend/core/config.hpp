#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/config_keys.hpp"

// User settings from config.toml. Every key is optional: a missing key keeps its default, a bad
// value (wrong type, out of range) is reported and keeps its default, an unknown key is reported
// and ignored, and a file that does not parse is ignored as a whole. Reading a config never fails.
namespace nordend::core {

// The places [sidebar] places_order and places_hidden name, in the sidebar's usual order, and
// "filesystem", in Drives since 0.14.2 (drives_order and drives_hidden name it): still taken here.
inline constexpr std::array<std::string_view, 9> kPlaceNames{"home",      "desktop", "documents",
                                                             "downloads", "music",   "pictures",
                                                             "videos",    "trash",   "filesystem"};

struct Config {
    struct Font {
        static constexpr float kUsualSize =
            config_key(ConfigKeyId::font_size).default_float;  // interface text, as drawn at zoom 1

        std::string family{config_key(ConfigKeyId::font_family).default_string};
        std::string monospace{config_key(ConfigKeyId::font_monospace).default_string};
        // The usual text size in logical pixels (8-32); everything else follows in proportion:
        // the other text, rows, paddings, icons. Followed live.
        float size{kUsualSize};

        // The interface's zoom: 1 at the usual size.
        [[nodiscard]] float zoom() const noexcept { return size / kUsualSize; }
    };

    struct Pointer {
        int double_click_ms{config_key(ConfigKeyId::pointer_double_click_ms).default_int};
        int double_click_distance =
            config_key(ConfigKeyId::pointer_double_click_distance).default_int;
    };

    struct Icon {
        // Nordend's icon in the desktop's accent, written to ~/.local/share/icons (ROADMAP 9.2);
        // false takes it away and leaves the installed one.
        bool follow_accent{config_key(ConfigKeyId::icon_follow_accent).default_bool};
    };

    struct Window {
        enum class TitleBar : std::uint8_t {
            integrated,  // Nordend's own header: the sidebar to the top, the path and the buttons
            compositor,  // the compositor's title bar, where it draws one
        };
        static_assert(config_key(ConfigKeyId::window_title_bar).enum_values.size() == 2 &&
                      config_key(ConfigKeyId::window_title_bar).enum_value(0) == "integrated" &&
                      config_key(ConfigKeyId::window_title_bar).enum_value(1) == "compositor");
        static constexpr TitleBar kDefaultTitleBar =
            config_key(ConfigKeyId::window_title_bar)
                        .enum_index(config_key(ConfigKeyId::window_title_bar).default_string) == 1
                ? TitleBar::compositor
                : TitleBar::integrated;
        TitleBar title_bar{kDefaultTitleBar};  // read at start
        float background_opacity{config_key(ConfigKeyId::window_background_opacity).default_float};
        // The window's corners, in logical pixels (0-24; 0 = square), where Nordend draws its
        // own frame; followed live.
        int corner_radius{config_key(ConfigKeyId::window_corner_radius).default_int};
        // Launching nordend [DIR] hands off to a running window (as --activate) instead of
        // opening a new one; --new-window opens a new window anyway. Read at start.
        bool activate_existing{config_key(ConfigKeyId::window_activate_existing).default_bool};
    };

    struct Terminal {
        // The terminal "Open in Terminal" and Terminal=true applications use, tried before
        // $TERMINAL; empty: $TERMINAL, xdg-terminal-exec, then the known ones. Followed live.
        std::string program{config_key(ConfigKeyId::terminal_program).default_string};
        std::vector<std::string> args;  // its own options, before the command
    };

    struct Open {
        // Enter on a program (an ELF executable or AppImage that may run) starts it; false:
        // Nordend never starts one, programs open as any other file. Followed live.
        bool programs{config_key(ConfigKeyId::open_programs).default_bool};
    };

    struct View {
        // A view and a sort order chosen in a folder are remembered for it (in state.toml) and
        // come back when it is opened again; other folders take the ones chosen last. Followed
        // live.
        bool per_folder{config_key(ConfigKeyId::view_per_folder).default_bool};
        // The scrollbars stay in sight; else they show while scrolled or under the pointer and
        // fade out a second after. Followed live.
        bool scrollbar_always_visible =
            config_key(ConfigKeyId::view_scrollbar_always_visible).default_bool;
        bool alternate_rows = config_key(ConfigKeyId::view_alternate_rows).default_bool;
        bool split_view = config_key(ConfigKeyId::view_split_view).default_bool;
        bool open_on_drag = config_key(ConfigKeyId::view_open_on_drag).default_bool;
    };

    struct Syntax {
        // Its keys, in text::Style's order.
        static constexpr std::array<std::string_view, 8> kKeys{
            config_key(ConfigKeyId::syntax_keyword).name,
            config_key(ConfigKeyId::syntax_type).name,
            config_key(ConfigKeyId::syntax_string).name,
            config_key(ConfigKeyId::syntax_number).name,
            config_key(ConfigKeyId::syntax_comment).name,
            config_key(ConfigKeyId::syntax_function).name,
            config_key(ConfigKeyId::syntax_added).name,
            config_key(ConfigKeyId::syntax_removed).name,
        };

        // Colours of source code in Quick Look and the info pane, "#rrggbb" as 0xRRGGBB, drawn
        // as written; one not given comes from the palette, made to read on the background.
        // Followed live.
        std::array<std::optional<std::uint32_t>, kKeys.size()> colours;
        std::optional<std::uint32_t> background;  // the code's page; else surface_container

        bool operator==(const Syntax&) const = default;
    };

    struct Sidebar {
        // A folder tree under the places: a chevron unfolds a folder's subfolders, read on a
        // worker one level at a time. Followed live.
        bool tree{config_key(ConfigKeyId::sidebar_tree).default_bool};
        // Places by name (kPlaceNames, kept in lower case) and drives by file system UUID or
        // mount point ("filesystem" for the root's entry): the listed ones first, in this order,
        // the hidden ones left out. A name in both lists stays visible. Followed live.
        std::vector<std::string> places_order;
        std::vector<std::string> places_hidden;
        std::vector<std::string> drives_order;
        std::vector<std::string> drives_hidden;
    };

    struct Thumbnails {
        // Folders whose files get thumbnails in memory only, never in the shared cache
        // (~/.cache/thumbnails): absolute, or "~/" for the home folder. Followed live.
        std::vector<std::string> skip;
        // The same for the disks mounted under /run/media and /media: USB drives, SD cards,
        // unlocked LUKS disks, VeraCrypt volumes. Followed live.
        bool skip_removable{config_key(ConfigKeyId::thumbnails_skip_removable).default_bool};
    };

    struct Network {
        // Disconnect network shares mounted by Nordend when the last window closes; shares
        // mounted elsewhere or with files open in other programs stay connected. Followed live.
        bool disconnect_on_quit{config_key(ConfigKeyId::network_disconnect_on_quit).default_bool};
    };

    struct Notifications {
        // A desktop notification when a long operation ends while the window is not active.
        // Followed live.
        bool long_operations{config_key(ConfigKeyId::notifications_long_operations).default_bool};
    };

    struct Render {
        // Draw on the CPU through Mesa (llvmpipe) instead of the GPU; slower, for machines
        // without a working GPU or when a GPU driver misbehaves. Read at start.
        bool software{config_key(ConfigKeyId::render_software).default_bool};
    };

    // A custom entry of the context menu ([[action]]): a program run on the selected entries,
    // shown only when every one of them passes the filters. Followed live.
    struct Action {
        std::string name;  // the menu's label
        // The command's words: split from a string by the Exec quoting rules, or the array as
        // written. Field codes: %f (one path a process), %F (all paths), %u, %U (file:// URIs),
        // %d (the folder shown), %%. No shell of Nordend's own.
        std::vector<std::string> exec;
        bool exec_words{false};  // given as an array: a code expands only as a whole word ("%F")
        bool files{true};        // kinds: shown for files...
        bool folders{false};     // ...and for folders
        // Case-insensitive globs on the whole name ("*.tar.gz"); any name when empty. With mime,
        // a match on either is enough.
        std::vector<std::string> patterns;
        std::vector<std::string> mime;  // types, subtypes included (as Open With)
        int min{1};                     // how many entries may be selected
        int max{0};                     // 0: no limit
        bool background{false};         // also on the folder's empty space, run on the folder
        std::string submenu;            // actions with the same one are grouped under it
        bool terminal{false};           // run in the terminal ([terminal], in_terminal)
    };

    Font font;
    Pointer pointer;
    Icon icon;
    Window window;
    Terminal terminal;
    Open open;
    View view;
    Syntax syntax;
    Sidebar sidebar;
    Thumbnails thumbnails;
    Network network;
    Notifications notifications;
    Render render;
    std::vector<Action> actions;  // in the file's order; a broken one is left out
};

struct ConfigResult {
    Config config;
    bool from_file{false};            // config.toml existed and parsed; false means pure defaults
    bool config_present{false};       // config.toml existed (even if unreadable or broken)
    bool from_overlay{false};         // settings.toml existed and parsed
    bool overlay_present{false};      // settings.toml existed (even if unreadable or broken)
    std::size_t overlay_problems{0};  // trailing problems that came from settings.toml
    // Which [syntax] values came from settings.toml (for --check-config contrast notes).
    std::array<bool, Config::Syntax::kKeys.size()> syntax_colour_from_overlay{};
    bool syntax_background_from_overlay{false};
    // One line per problem, ready to print: "<file>:<line>:<column>: <what>".
    std::vector<std::string> problems;
};

enum class ConfigMode : std::uint8_t {
    config,   // full config.toml: every key, arrays, [[action]], legacy [sidebar] aliases
    overlay,  // settings.toml: only scalar keys from the key table
};

// $XDG_CONFIG_HOME/nordend/config.toml, else $HOME/.config/nordend/config.toml; empty when
// neither variable is set.
[[nodiscard]] std::filesystem::path default_config_path();

// settings.toml beside config_path; empty when config_path is empty.
[[nodiscard]] std::filesystem::path settings_overlay_path(const std::filesystem::path& config_path);

// $XDG_CONFIG_HOME/nordend/settings.toml, else $HOME/.config/nordend/settings.toml; empty when
// neither variable is set.
[[nodiscard]] std::filesystem::path default_settings_path();

// Parses TOML text on top of base (defaults when omitted). source names the file in problems.
[[nodiscard]] ConfigResult parse_config(std::string_view text, std::string_view source,
                                        Config base = {}, ConfigMode mode = ConfigMode::config);

// Reads config.toml at path and, if present, settings.toml beside it. A missing file is not a
// problem: defaults, from_file = false.
[[nodiscard]] ConfigResult load_config(const std::filesystem::path& path);

}  // namespace nordend::core
