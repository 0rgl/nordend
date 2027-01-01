#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/views/browser.hpp"

namespace nordend::app {

inline constexpr const char* kUsage =
    "usage: nordend [--activate | --new-window] [--config FILE] [--check-config] [--software]\n"
    "               [--test-scene] [--version] [--about] [--help] [DIR]\n"
    "       nordend --pick [--multiple] [--folders] [--title TEXT] [--accept-label TEXT]\n"
    "               [--filter LABEL [--glob PATTERN]... [--mime TYPE]...]... [--current-filter N]\n"
    "               [--parent wayland:HANDLE] [DIR]\n"
    "       nordend --reveal|--properties [--] PATH...\n"
    "       nordend --set-file-chooser | --unset-file-chooser\n"
    "       nordend --set-file-manager | --unset-file-manager\n"
    "  DIR             the folder to show, or trash:/// (default: your home folder; with --pick,\n"
    "                  the last one)\n"
    "  --activate      focus a running window (with DIR, open it in a tab); else open a new "
    "window\n"
    "  --new-window    open a new window even when [window] activate_existing is true\n"
    "  --pick          choose a file (Enter, Ctrl+Enter) and print its file:// URI; Escape "
    "cancels\n"
    "                  (status 0, nothing printed); with filters, a last line filter:N\n"
    "  --multiple      with --pick: the selected files, one URI a line\n"
    "  --folders       with --pick: choose folders instead of files\n"
    "  --title TEXT    with --pick: the window's title\n"
    "  --accept-label  with --pick: the word on the choosing button (\"Open\")\n"
    "  --filter LABEL  with --pick: a filter offered, of the --glob and --mime after it\n"
    "  --current-filter N  the filter in use at first (0 = the first --filter)\n"
    "  --parent        with --pick: the application's window, as xdg-foreign exports it\n"
    "  --save          with --pick: save; --name NAME proposes the name, each --file NAME is\n"
    "                  saved into the folder chosen instead\n"
    "  --choice ID LABEL DEFAULT  an application's choice, its --option ID LABEL after it (none:\n"
    "                  a checkbox, true or false); printed as choice:ID=VALUE\n"
    "  --config FILE   read FILE instead of ~/.config/nordend/config.toml\n"
    "  --software      render on the CPU (Mesa llvmpipe) instead of the GPU\n"
    "  --test-scene    show the renderer test scene instead of a folder\n"
    "  --check-config  report problems in the config file and exit (status 1 if any)\n"
    "  --version       print the version and exit\n"
    "  --about         print what Nordend runs on, for a bug report, and exit\n"
    "  -h, --help      print this help and exit\n"
    "  --reveal PATH...      show each PATH selected in its folder (a tab per folder)\n"
    "  --properties PATH...  the same, with the info pane's details open\n"
    "  --set-file-chooser    make Nordend the desktop's file chooser (your portals.conf) and exit\n"
    "  --unset-file-chooser  give the file chooser back to the desktop and exit\n"
    "  --set-file-manager    make \"Show in Folder\" open Nordend (a D-Bus service file) and exit\n"
    "  --unset-file-manager  give \"Show in Folder\" back to the desktop and exit\n";

enum class Command : std::uint8_t {
    window,
    check_config,
    version,
    about,
    help,
    set_file_chooser,
    unset_file_chooser,
    set_file_manager,
    unset_file_manager,
};

// --pick and what goes with it (ROADMAP 4, the portal's file chooser).
struct PickArgs {
    bool asked{false};
    std::string title;
    std::string parent;  // "wayland:HANDLE"
    views::Browser::Pick pick;
};

struct CliArgs {
    Command command{Command::window};
    std::filesystem::path config_path;
    std::filesystem::path start_dir;
    bool activate{false};
    bool new_window{false};
    bool software{false};
    bool test_scene{false};
    // --reveal / --properties: the items to show selected in their folders (issue #16).
    bool reveal{false};
    bool reveal_details{false};
    std::vector<std::filesystem::path> reveal_items;
    PickArgs pick;
};

enum class SoftwareRenderSource : std::uint8_t {
    none,
    flag,
    config,
    environment,
};

// True when LIBGL_ALWAYS_SOFTWARE has a Mesa-truthy value ("1", "true", "t", "yes", "y").
[[nodiscard]] bool env_enables_software_render(const char* value) noexcept;

// Precedence: --software > [render] software > LIBGL_ALWAYS_SOFTWARE already in the environment.
[[nodiscard]] SoftwareRenderSource resolve_software_render(bool flag, bool config_software,
                                                           bool env_software) noexcept;

// Short label for --about and logs ("--software", "[render] software", "LIBGL_ALWAYS_SOFTWARE").
[[nodiscard]] std::string_view software_render_source_label(SoftwareRenderSource source) noexcept;

// Parses command-line arguments excluding argv[0]. Returns an error message on usage errors.
[[nodiscard]] std::expected<CliArgs, std::string> parse_args(
    std::span<const std::string_view> argv);

[[nodiscard]] std::expected<CliArgs, std::string> parse_args(int argc, const char* const* argv);

// The folder to open: DIR as given (made absolute, ".." resolved), else $HOME, else "/".
// fs::trash_path() is returned unchanged.
[[nodiscard]] std::filesystem::path start_folder(const std::filesystem::path& given);

// Resolves a folder given on the command line for org.freedesktop.Application.Open into an
// absolute path without requiring it to exist; fs::trash_path() is returned unchanged.
[[nodiscard]] std::filesystem::path resolve_open_folder(const std::filesystem::path& given);

// Arguments for the child `nordend --pick --folders` opened by "Choose Folder…", forwarding
// --config and --software from the parent window.
[[nodiscard]] std::vector<std::string> folder_chooser_args(const CliArgs& args, std::string title,
                                                           const std::filesystem::path& start);

}  // namespace nordend::app
