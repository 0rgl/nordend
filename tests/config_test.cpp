#include "nordend/core/config.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/config_keys.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "temp_dir.hpp"

using nordend::core::apply_settings_overlay;
using nordend::core::Config;
using nordend::core::config_key;
using nordend::core::config_keys;
using nordend::core::config_section_count;
using nordend::core::ConfigKey;
using nordend::core::ConfigKeyId;
using nordend::core::ConfigKeyType;
using nordend::core::ConfigMode;
using nordend::core::ConfigResult;
using nordend::core::default_config_path;
using nordend::core::default_settings_path;
using nordend::core::find_config_key;
using nordend::core::format_settings_overlay;
using nordend::core::has_config_section;
using nordend::core::load_config;
using nordend::core::load_settings_overlay;
using nordend::core::parse_config;
using nordend::core::parse_settings_overlay;
using nordend::core::read_text_file;
using nordend::core::remove_file_atomically;
using nordend::core::reset_settings;
using nordend::core::set_setting;
using nordend::core::settings_overlay_path;
using nordend::core::SettingsOverlay;
using nordend::core::SettingsOverlayResult;
using nordend::core::SettingValue;
using nordend::core::sync_directory;
using nordend::core::TextFile;
using nordend::core::TextFileStatus;
using nordend::core::unset_setting;
using nordend::core::validate_setting;

using nordend::test::TempDir;

namespace {

ConfigResult parse(std::string_view text) { return parse_config(text, "test.toml"); }

void check_defaults(const Config& config) {
    const Config defaults;
    CHECK(config.window.background_opacity == defaults.window.background_opacity);
    CHECK(config.font.family == defaults.font.family);
    CHECK(config.window.corner_radius == defaults.window.corner_radius);
    CHECK_FALSE(config.window.activate_existing);
    CHECK(config.font.monospace == defaults.font.monospace);
    CHECK(config.font.size == defaults.font.size);
    CHECK(config.pointer.double_click_ms == defaults.pointer.double_click_ms);
    CHECK(config.pointer.double_click_distance == defaults.pointer.double_click_distance);
    CHECK(config.icon.follow_accent == defaults.icon.follow_accent);
    CHECK(config.terminal.program.empty());
    CHECK(config.terminal.args.empty());
    CHECK(config.open.programs);
    CHECK_FALSE(config.sidebar.tree);
    CHECK(config.sidebar.places_order.empty());
    CHECK(config.sidebar.places_hidden.empty());
    CHECK(config.sidebar.drives_order.empty());
    CHECK(config.sidebar.drives_hidden.empty());
    CHECK(config.thumbnails.skip.empty());
    CHECK(config.thumbnails.skip_removable);
    CHECK_FALSE(config.render.software);
    CHECK(config.actions.empty());
}

bool contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

// Sets an environment variable for one scope, restoring the old value after.
struct ScopedEnv {
    std::string name;
    bool had_value{false};
    std::string old_value;

    ScopedEnv(std::string variable, const char* value) : name{std::move(variable)} {
        if (const char* old = std::getenv(name.c_str()); old != nullptr) {
            had_value = true;
            old_value = old;
        }
        if (value != nullptr) {
            setenv(name.c_str(), value, 1);
        } else {
            unsetenv(name.c_str());
        }
    }

    ~ScopedEnv() {
        if (had_value) {
            setenv(name.c_str(), old_value.c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    ScopedEnv& operator=(ScopedEnv&&) = delete;
};

}  // namespace

TEST_CASE("an empty file gives the defaults and no problems") {
    const ConfigResult result = parse("");
    CHECK(result.from_file);
    CHECK(result.problems.empty());
    check_defaults(result.config);
}

TEST_CASE("every key is read") {
    const ConfigResult result = parse(R"(
[font]
family = "Inter:weight=medium"
monospace = "JetBrains Mono"
size = 15

[pointer]
double_click_ms = 250
double_click_distance = 0

[window]
title_bar = "compositor"
corner_radius = 0
activate_existing = true

[icon]
follow_accent = false

[terminal]
program = "ghostty"
args = ["--gtk-single-instance=false"]

[sidebar]
tree = true
places_order = ["downloads", "home"]
places_hidden = ["music"]
drives_order = ["/mnt/data"]
drives_hidden = ["0F1E-2D3C"]

[render]
software = true
)");
    CHECK(result.problems.empty());
    CHECK(result.config.font.family == "Inter:weight=medium");
    CHECK(result.config.font.monospace == "JetBrains Mono");
    CHECK(result.config.font.size == 15.0F);
    CHECK(result.config.pointer.double_click_ms == 250);
    CHECK(result.config.pointer.double_click_distance == 0);
    CHECK(result.config.window.title_bar == Config::Window::TitleBar::compositor);
    CHECK(result.config.window.corner_radius == 0);
    CHECK(result.config.window.activate_existing);
    CHECK_FALSE(result.config.icon.follow_accent);
    CHECK(result.config.terminal.program == "ghostty");
    CHECK(result.config.terminal.args == std::vector<std::string>{"--gtk-single-instance=false"});
    CHECK(result.config.sidebar.tree);
    CHECK(result.config.sidebar.places_order == std::vector<std::string>{"downloads", "home"});
    CHECK(result.config.sidebar.places_hidden == std::vector<std::string>{"music"});
    CHECK(result.config.sidebar.drives_order == std::vector<std::string>{"/mnt/data"});
    CHECK(result.config.sidebar.drives_hidden == std::vector<std::string>{"0F1E-2D3C"});
    CHECK(result.config.render.software);
}

TEST_CASE("dotted keys work like sections") {
    const ConfigResult result = parse("pointer.double_click_ms = 500\n");
    CHECK(result.problems.empty());
    CHECK(result.config.pointer.double_click_ms == 500);
}

TEST_CASE("a syntax error ignores the whole file and says where") {
    const ConfigResult result = parse(R"([pointer]
double_click_ms = 250
double_click_distance = = 3
)");
    CHECK_FALSE(result.from_file);
    REQUIRE(result.problems.size() == 1);
    CHECK(result.problems[0].starts_with("test.toml:3:"));
    CHECK(contains(result.problems[0], "whole file is ignored"));
    check_defaults(result.config);
}

TEST_CASE("unknown sections and keys are reported, the rest still applies") {
    const ConfigResult result = parse(R"([pointer]
dubble_click_ms = 250
double_click_distance = 8

[colours]
accent = "#ff0000"
)");
    CHECK(result.from_file);
    REQUIRE(result.problems.size() == 2);
    CHECK(result.problems[0] == "test.toml:2:1: unknown key 'pointer.dubble_click_ms'; ignored");
    CHECK(contains(result.problems[1], "test.toml:5:"));
    CHECK(contains(result.problems[1], "'colours'"));
    CHECK(result.config.pointer.double_click_distance == 8);
    CHECK(result.config.pointer.double_click_ms == Config{}.pointer.double_click_ms);
}

TEST_CASE("a wrong type keeps the default and names both types") {
    const ConfigResult result = parse(R"([pointer]
double_click_ms = "fast"
double_click_distance = 4.5

[font]
family = 12

[icon]
follow_accent = "no"
)");
    REQUIRE(result.problems.size() == 4);
    CHECK(result.problems[0] ==
          "test.toml:2:19: 'pointer.double_click_ms' must be an integer, got a string; using 400");
    CHECK(contains(result.problems[1], "got a number with decimals"));
    CHECK(contains(result.problems[2], "'font.family' must be a string, got an integer"));
    CHECK(result.problems[3] ==
          "test.toml:9:17: 'icon.follow_accent' must be true or false, got a string; using true");
    check_defaults(result.config);
}

TEST_CASE("values out of range keep the default") {
    const ConfigResult result = parse(R"([pointer]
double_click_ms = 99
double_click_distance = 51
)");
    REQUIRE(result.problems.size() == 2);
    CHECK(contains(result.problems[0], "between 100 and 2000, got 99"));
    CHECK(contains(result.problems[1], "between 0 and 50, got 51"));
    check_defaults(result.config);

    const ConfigResult limits = parse(R"([pointer]
double_click_ms = 2000
double_click_distance = 50
)");
    CHECK(limits.problems.empty());
    CHECK(limits.config.pointer.double_click_ms == 2000);
    CHECK(limits.config.pointer.double_click_distance == 50);
}

TEST_CASE("an empty font family keeps the default") {
    const ConfigResult result = parse("font.family = \"\"\n");
    REQUIRE(result.problems.size() == 1);
    CHECK(contains(result.problems[0], "must not be empty"));
    check_defaults(result.config);
}

TEST_CASE("a section given as a plain value is reported") {
    const ConfigResult result = parse("font = \"Inter\"\n");
    REQUIRE(result.problems.size() == 1);
    CHECK(contains(result.problems[0], "'font' must be a section ([font]), got a string"));
    check_defaults(result.config);
}

TEST_CASE("load_config: missing file, real file, directory") {
    const TempDir dir;

    const ConfigResult missing = load_config(dir.path / "absent.toml");
    CHECK_FALSE(missing.from_file);
    CHECK(missing.problems.empty());
    check_defaults(missing.config);

    const std::filesystem::path file = dir.write("config.toml", "pointer.double_click_ms = 300\n");
    const ConfigResult loaded = load_config(file);
    CHECK(loaded.from_file);
    CHECK(loaded.problems.empty());
    CHECK(loaded.config.pointer.double_click_ms == 300);

    const std::filesystem::path broken = dir.write("broken.toml", "[pointer\n");
    const ConfigResult bad = load_config(broken);
    REQUIRE(bad.problems.size() == 1);
    CHECK(bad.problems[0].starts_with(broken.string() + ":1:"));

    const ConfigResult directory = load_config(dir.path);
    REQUIRE(directory.problems.size() == 1);
    CHECK(contains(directory.problems[0], "not a regular file"));
}

TEST_CASE("read_text_file: a FIFO is not waited on, a file over its limit is not read") {
    const TempDir dir;
    const std::filesystem::path fifo = dir.path / "pipe";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    const TextFile from_fifo = read_text_file(fifo);  // returns at once: nothing writes to it
    CHECK(from_fifo.exists);
    CHECK(from_fifo.error == "not a regular file");

    const std::filesystem::path file = dir.write("two.txt", "line\nline\n");
    CHECK(read_text_file(file).text == "line\nline\n");
    CHECK(read_text_file(file, 10).text == "line\nline\n");
    const TextFile over = read_text_file(file, 9);
    CHECK(over.exists);
    CHECK(over.text.empty());
    CHECK(over.error == "larger than 9 bytes");

    const TextFile missing = read_text_file(dir.path / "missing");
    CHECK_FALSE(missing.exists);
    CHECK(missing.error.empty());
    CHECK_FALSE(read_text_file(file / "under-a-file").exists);
}

TEST_CASE("the example config parses clean and matches the defaults") {
    const ConfigResult result = load_config(NORDEND_EXAMPLE_CONFIG);
    CHECK(result.from_file);
    CHECK(result.problems.empty());
    check_defaults(result.config);

    // Its [sidebar] examples, written in, parse clean too.
    std::string text = nordend::core::read_text_file(NORDEND_EXAMPLE_CONFIG).text;
    for (const std::string_view key :
         {"places_order", "places_hidden", "drives_order", "drives_hidden"}) {
        const std::size_t at = text.find(std::format("# {} = ", key));
        REQUIRE(at != std::string::npos);
        text.erase(at, 2);
    }
    const ConfigResult written_in = parse(text);
    CHECK(written_in.problems.empty());
    CHECK(written_in.config.sidebar.places_hidden == std::vector<std::string>{"desktop", "music"});
    CHECK(written_in.config.sidebar.drives_hidden == std::vector<std::string>{"/mnt/backup"});
}

TEST_CASE("default_config_path follows XDG_CONFIG_HOME, then HOME") {
    const ScopedEnv home{"HOME", "/home/someone"};
    {
        const ScopedEnv xdg{"XDG_CONFIG_HOME", "/tmp/xdg"};
        CHECK(default_config_path() == "/tmp/xdg/nordend/config.toml");
    }
    {
        const ScopedEnv xdg{"XDG_CONFIG_HOME", "relative/ignored"};
        CHECK(default_config_path() == "/home/someone/.config/nordend/config.toml");
    }
    {
        const ScopedEnv xdg{"XDG_CONFIG_HOME", nullptr};
        CHECK(default_config_path() == "/home/someone/.config/nordend/config.toml");
        const ScopedEnv no_home{"HOME", nullptr};
        CHECK(default_config_path().empty());
    }
}

TEST_CASE("background opacity accepts finite numbers from zero to one") {
    for (const std::string value : {"0", "1", "0.7", "1.0", "0.0"}) {
        const auto result = parse("[window]\nbackground_opacity = " + value);
        CHECK(result.problems.empty());
        CHECK(result.config.window.background_opacity == doctest::Approx(std::stod(value)));
    }
    for (const std::string value : {"-0.1", "1.1", "nan", "inf", "-inf", "true", "\"0.7\""}) {
        const auto result = parse("[window]\nbackground_opacity = " + value);
        CAPTURE(value);
        REQUIRE(result.problems.size() == 1);
        CHECK(contains(result.problems[0],
                       "'window.background_opacity' must be a number between 0 and 1"));
        CHECK(result.config.window.background_opacity == 1.0F);
    }
}

TEST_CASE("window corner radius: 0 to 24, else the default") {
    CHECK(parse("").config.window.corner_radius == 12);
    for (const int value : {0, 1, 24}) {
        const auto result = parse("[window]\ncorner_radius = " + std::to_string(value));
        CAPTURE(value);
        CHECK(result.problems.empty());
        CHECK(result.config.window.corner_radius == value);
    }
    for (const std::string value : {"-1", "25", "12.5", "\"0\"", "true"}) {
        const auto result = parse("[window]\ncorner_radius = " + value);
        CAPTURE(value);
        CHECK(result.problems.size() == 1);
        CHECK(result.config.window.corner_radius == 12);
    }
}

TEST_CASE("window activate_existing takes true or false, else the default") {
    CHECK_FALSE(parse("").config.window.activate_existing);
    {
        const auto on = parse("[window]\nactivate_existing = true");
        CHECK(on.problems.empty());
        CHECK(on.config.window.activate_existing);
    }
    {
        const auto off = parse("[window]\nactivate_existing = false");
        CHECK(off.problems.empty());
        CHECK_FALSE(off.config.window.activate_existing);
    }
    for (const std::string value : {"1", "0", "\"true\"", "[]"}) {
        const auto result = parse("[window]\nactivate_existing = " + value);
        CAPTURE(value);
        REQUIRE(result.problems.size() == 1);
        CHECK(contains(result.problems[0], "'window.activate_existing' must be true or false"));
        CHECK_FALSE(result.config.window.activate_existing);
    }
}

TEST_CASE("font size: 8 to 32, whole or not, else the default") {
    const Config defaults;
    CHECK(defaults.font.size == 13.0F);
    CHECK(defaults.font.zoom() == 1.0F);
    for (const std::string value : {"8", "13", "15", "17.5", "32", "32.0"}) {
        const auto result = parse("[font]\nsize = " + value);
        CAPTURE(value);
        CHECK(result.problems.empty());
        CHECK(result.config.font.size == doctest::Approx(std::stod(value)));
    }
    CHECK(parse("[font]\nsize = 26").config.font.zoom() == 2.0F);
    for (const std::string value : {"7.9", "33", "0", "-13", "nan", "inf", "\"15\"", "true"}) {
        const auto result = parse("[font]\nsize = " + value);
        CAPTURE(value);
        REQUIRE(result.problems.size() == 1);
        CHECK(contains(result.problems[0], "'font.size' must be"));
        CHECK(result.config.font.size == 13.0F);
    }
}

TEST_CASE("terminal: a program and a list of strings, else nothing changes") {
    const auto alone = parse("[terminal]\nprogram = \"foot\"\n");
    CHECK(alone.problems.empty());
    CHECK(alone.config.terminal.program == "foot");
    CHECK(alone.config.terminal.args.empty());
    CHECK(parse("[terminal]\nargs = []\n").problems.empty());

    for (const std::string text : {"program = 3", "program = \"\"", "args = \"--big\"",
                                   "args = [\"--big\", 1]", "args = [[\"--big\"]]"}) {
        const auto result = parse("[terminal]\n" + text + "\n");
        CAPTURE(text);
        REQUIRE(result.problems.size() == 1);
        CHECK(contains(result.problems[0],
                       text.starts_with("program") ? "'terminal.program'" : "'terminal.args'"));
        CHECK(result.config.terminal.program.empty());
        CHECK(result.config.terminal.args.empty());
    }
}

TEST_CASE("view: scrollbar_always_visible is off unless turned on") {
    CHECK_FALSE(parse("").config.view.scrollbar_always_visible);
    const auto on = parse("[view]\nscrollbar_always_visible = true\n");
    CHECK(on.problems.empty());
    CHECK(on.config.view.scrollbar_always_visible);
    const auto wrong = parse("[view]\nscrollbar_always_visible = \"yes\"\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(contains(wrong.problems[0], "'view.scrollbar_always_visible'"));
    CHECK_FALSE(wrong.config.view.scrollbar_always_visible);
}

TEST_CASE("view: split_view is off unless turned on") {
    CHECK_FALSE(parse("").config.view.split_view);
    CHECK(parse("[view]\nsplit_view = true\n").config.view.split_view);
    const auto wrong = parse("[view]\nsplit_view = 1\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK_FALSE(wrong.config.view.split_view);
}

TEST_CASE("view: open_on_drag is read, a wrong value keeps the default") {
    const bool usual = parse("").config.view.open_on_drag;
    CHECK(parse("[view]\nopen_on_drag = true\n").config.view.open_on_drag);
    CHECK_FALSE(parse("[view]\nopen_on_drag = false\n").config.view.open_on_drag);
    const auto wrong = parse("[view]\nopen_on_drag = 1\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(wrong.config.view.open_on_drag == usual);
}

TEST_CASE("view: alternate_rows is off unless turned on") {
    CHECK_FALSE(parse("").config.view.alternate_rows);
    const auto on = parse("[view]\nalternate_rows = true\n");
    CHECK(on.problems.empty());
    CHECK(on.config.view.alternate_rows);
    const auto wrong = parse("[view]\nalternate_rows = 1\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(contains(wrong.problems[0], "'view.alternate_rows'"));
    CHECK_FALSE(wrong.config.view.alternate_rows);
}

TEST_CASE("view: per_folder is off unless turned on; anything but a boolean is reported") {
    CHECK_FALSE(parse("").config.view.per_folder);
    const auto on = parse("[view]\nper_folder = true\n");
    CHECK(on.problems.empty());
    CHECK(on.config.view.per_folder);
    const auto wrong = parse("[view]\nper_folder = 1\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(contains(wrong.problems[0], "'view.per_folder'"));
    CHECK_FALSE(wrong.config.view.per_folder);
    CHECK(parse("[view]\nmode = \"grid\"\n").problems.size() == 1);
}

TEST_CASE("open: programs may be turned off; anything but a boolean is reported") {
    const auto off = parse("[open]\nprograms = false\n");
    CHECK(off.problems.empty());
    CHECK_FALSE(off.config.open.programs);
    const auto wrong = parse("[open]\nprograms = \"no\"\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(contains(wrong.problems[0], "'open.programs'"));
    CHECK(wrong.config.open.programs);
    const auto unknown = parse("[open]\nscripts = true\n");
    CHECK(unknown.problems.size() == 1);
}

TEST_CASE("thumbnails: folders kept out of the cache, removable disks too unless turned off") {
    const auto set = parse(
        "[thumbnails]\nskip = [\"~/Private\", \"/srv/vault\", \"~\"]\nskip_removable = false\n");
    CHECK(set.problems.empty());
    CHECK(set.config.thumbnails.skip == std::vector<std::string>{"~/Private", "/srv/vault", "~"});
    CHECK_FALSE(set.config.thumbnails.skip_removable);
    const auto relative = parse("[thumbnails]\nskip = [\"Private\", \"/srv/vault\"]\n");
    REQUIRE(relative.problems.size() == 1);
    CHECK(contains(relative.problems[0], "'thumbnails.skip'"));
    CHECK(relative.config.thumbnails.skip == std::vector<std::string>{"/srv/vault"});
    const auto mixed = parse("[thumbnails]\nskip = [\"~/Private\", 3]\n");
    REQUIRE(mixed.problems.size() == 1);
    CHECK(mixed.config.thumbnails.skip == std::vector<std::string>{"~/Private"});
    const auto wrong = parse("[thumbnails]\nskip_removable = \"no\"\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(wrong.config.thumbnails.skip_removable);
}

TEST_CASE("sidebar: the tree may be turned on; anything but a boolean is reported") {
    const auto on = parse("[sidebar]\ntree = true\n");
    CHECK(on.problems.empty());
    CHECK(on.config.sidebar.tree);
    const auto wrong = parse("[sidebar]\ntree = \"yes\"\n");
    REQUIRE(wrong.problems.size() == 1);
    CHECK(contains(wrong.problems[0], "'sidebar.tree'"));
    CHECK_FALSE(wrong.config.sidebar.tree);
}

TEST_CASE("sidebar: places by name in any case, devices as written; a bad name is said alone") {
    const auto result = parse(R"([sidebar]
places_order = ["Home", "downloadz", "DOWNLOADS"]
places_hidden = ["music", 3, ""]
drives_order = ["/mnt/data", "0f1e-2d3c"]
drives_hidden = "music"
)");
    REQUIRE(result.problems.size() == 4);
    CHECK(
        result.problems[0].starts_with("test.toml:2:25: unknown place 'downloadz' in "
                                       "'sidebar.places_order'; ignored (home, desktop,"));
    CHECK(
        result.problems[1].starts_with("test.toml:3:27: 'sidebar.places_hidden' must hold "
                                       "strings, got an integer"));
    CHECK(
        result.problems[2].starts_with("test.toml:3:30: 'sidebar.places_hidden' must not hold "
                                       "an empty name"));
    CHECK(result.problems[3].starts_with(
        "test.toml:5:17: 'sidebar.drives_hidden' must be a list of strings, got a string"));
    // The good names stay: a typo does not bring the usual order back.
    CHECK(result.config.sidebar.places_order == std::vector<std::string>{"home", "downloads"});
    CHECK(result.config.sidebar.places_hidden == std::vector<std::string>{"music"});
    CHECK(result.config.sidebar.drives_order == std::vector<std::string>{"/mnt/data", "0f1e-2d3c"});
    CHECK(result.config.sidebar.drives_hidden.empty());
}

TEST_CASE("sidebar: devices_order and devices_hidden, the names before Drives, still work") {
    const auto result = parse(R"([sidebar]
devices_order = ["/mnt/data", "filesystem"]
devices_hidden = ["/mnt/backup"]
)");
    CHECK(result.problems.empty());
    CHECK(result.config.sidebar.drives_order ==
          std::vector<std::string>{"/mnt/data", "filesystem"});
    CHECK(result.config.sidebar.drives_hidden == std::vector<std::string>{"/mnt/backup"});

    // An old order never named the file system, a place then: it stays first in Drives.
    CHECK(parse("[sidebar]\ndevices_order = [\"/mnt/data\"]\n").config.sidebar.drives_order ==
          std::vector<std::string>{"filesystem", "/mnt/data"});

    // With the new key there too, the old one is said and left out.
    const auto both = parse(R"([sidebar]
drives_order = ["/mnt/a"]
devices_order = ["/mnt/b"]
)");
    REQUIRE(both.problems.size() == 1);
    CHECK(
        both.problems[0].starts_with("test.toml:3:17: 'sidebar.devices_order' is the old name "
                                     "of 'sidebar.drives_order'"));
    CHECK(both.config.sidebar.drives_order == std::vector<std::string>{"/mnt/a"});
}

TEST_CASE("sidebar: \"filesystem\" among the places is still read, for Drives to take it") {
    const auto result = parse(R"([sidebar]
places_hidden = ["FileSystem", "music"]
devices_order = ["/mnt/data"]
)");
    CHECK(result.problems.empty());  // --check-config's notes say where it goes now
    CHECK(result.config.sidebar.places_hidden == std::vector<std::string>{"filesystem", "music"});
    // Hidden among the places, the file system is not put first in the old order: it stays hidden.
    CHECK(result.config.sidebar.drives_order == std::vector<std::string>{"/mnt/data"});
}

TEST_CASE("sidebar: a name in both the order and the hidden ones is said where the order has it") {
    const auto result = parse(R"([sidebar]
places_order = ["home", "Downloads"]
places_hidden = ["downloads", "music"]
drives_order = ["0F1E-2D3C", "/mnt/Data"]
drives_hidden = ["0f1e-2d3c", "/mnt/data"]
)");
    REQUIRE(result.problems.size() == 2);
    CHECK(
        result.problems[0].starts_with("test.toml:2:25: 'Downloads' is in both "
                                       "'sidebar.places_order' and 'sidebar.places_hidden'; it "
                                       "stays visible"));
    CHECK(
        result.problems[1].starts_with("test.toml:4:17: '0F1E-2D3C' is in both "
                                       "'sidebar.drives_order' and 'sidebar.drives_hidden'"));
    // Both lists keep it: the sidebar shows it.
    CHECK(result.config.sidebar.places_hidden == std::vector<std::string>{"downloads", "music"});
}

TEST_CASE("actions: every key, the defaults, a line or a list, in the file's order") {
    const auto result = parse(R"(
[[action]]
name = "Extract Here"
patterns = ["*.zip", "*.tar.gz"]
exec = "peazip -ext2here %F"

[[action]]
name = "Add to ZIP"
submenu = "PeaZip"
kinds = ["file", "folder"]
mime = ["image/jpeg"]
min = 2
max = 9
background = true
terminal = true
exec = ["sh", "-c", 'echo "$@" %f', "sh", "%F"]
)");
    CHECK(result.problems.empty());
    REQUIRE(result.config.actions.size() == 2);
    const Config::Action& extract = result.config.actions[0];
    CHECK(extract.name == "Extract Here");
    CHECK(extract.exec == std::vector<std::string>{"peazip", "-ext2here", "%F"});
    CHECK_FALSE(extract.exec_words);
    CHECK(extract.patterns == std::vector<std::string>{"*.zip", "*.tar.gz"});
    CHECK(extract.files);
    CHECK_FALSE(extract.folders);
    CHECK(extract.mime.empty());
    CHECK(extract.min == 1);
    CHECK(extract.max == 0);
    CHECK_FALSE(extract.background);
    CHECK(extract.submenu.empty());
    CHECK_FALSE(extract.terminal);
    const Config::Action& zip = result.config.actions[1];
    CHECK(zip.exec == std::vector<std::string>{"sh", "-c", "echo \"$@\" %f", "sh", "%F"});
    CHECK(zip.exec_words);  // %f inside the script's text is text
    CHECK(zip.files);
    CHECK(zip.folders);
    CHECK(zip.mime == std::vector<std::string>{"image/jpeg"});
    CHECK(zip.min == 2);
    CHECK(zip.max == 9);
    CHECK(zip.background);
    CHECK(zip.submenu == "PeaZip");
    CHECK(zip.terminal);
}

TEST_CASE("actions: a broken one is left out and said so, the others load") {
    const std::vector<std::pair<std::string, std::string>> broken{
        {"exec = \"tool %F\"", "'action[2]' needs a name"},
        {"name = \"X\"", "'action[2]' needs an exec"},
        {"name = \"X\"\nexec = \"tool \\\"open\"", "cannot be split"},
        {"name = \"X\"\nexec = \"   \"", "cannot be split"},
        {"name = \"X\"\nexec = \"tool %i %F\"", "unknown field code '%i'"},
        {"name = \"X\"\nexec = \"tool 50%\"", "unknown field code '%'"},
        {"name = \"X\"\nexec = \"tool %F %f\"", "both as a list"},
        {"name = \"X\"\nexec = [\"tool\", \"%k\"]", "unknown field code '%k'"},
        {"name = \"X\"\nexec = [\"tool\", \"%F\", \"%u\"]", "both as a list"},
        {"name = \"X\"\nexec = []", "must start with a program"},
        {"name = \"X\"\nexec = [\"tool\", 3]", "must be a list of strings"},
        {"name = \"X\"\nexec = 3", "must be a string or a list of strings"},
        {"name = \"X\"\nexec = \"t\"\nkinds = []", R"(must name "file", "folder" or both)"},
        {"name = \"X\"\nexec = \"t\"\nkinds = [\"link\"]", "got \"link\""},
        {"name = \"X\"\nexec = \"t\"\nmime = [\"image/*\"]", "wildcards"},
        {"name = \"X\"\nexec = \"t\"\nmime = [\"png\"]", "is not a type"},
        {"name = \"X\"\nexec = \"t\"\nmin = 0", "must be between 1"},
        {"name = \"X\"\nexec = \"t\"\nmin = 3\nmax = 2", "max (2) is less than min (3)"},
        {"name = \"X\"\nexec = \"t\"\npattern = [\"*.zip\"]", "unknown key 'action[2].pattern'"},
        {"name = \"\"\nexec = \"t\"", "must not be empty"},
    };
    for (const auto& [body, said] : broken) {
        CAPTURE(body);
        const auto result = parse("[[action]]\nname = \"A\"\nexec = \"a\"\n\n[[action]]\n" + body +
                                  "\n\n[[action]]\nname = \"C\"\nexec = \"c\"\n");
        REQUIRE(result.config.actions.size() == 2);
        CHECK(result.config.actions[0].name == "A");
        CHECK(result.config.actions[1].name == "C");
        REQUIRE(result.problems.size() >= 2);
        CHECK(contains(result.problems.front(), said));
        CHECK(contains(result.problems.back(), "'action[2]'"));
        CHECK(contains(result.problems.back(), "is left out"));
    }
    const auto plain = parse("action = \"x\"\n");
    REQUIRE(plain.problems.size() == 1);
    CHECK(contains(plain.problems[0], "'action' must be a list of tables ([[action]])"));
}

TEST_CASE("syntax: colours as \"#rrggbb\", each optional; a bad one keeps the theme's") {
    const auto none = parse("");
    for (const auto& colour : none.config.syntax.colours) {
        CHECK_FALSE(colour.has_value());
    }
    CHECK_FALSE(none.config.syntax.background.has_value());

    const auto set = parse(
        "[syntax]\nkeyword = \"#C678dd\"\nremoved = \"#e06c75\"\n"
        "background = \"#21252b\"\n");
    CHECK(set.problems.empty());
    CHECK(set.config.syntax.colours[0] == 0xC678DDU);
    CHECK(set.config.syntax.colours[7] == 0xE06C75U);
    CHECK_FALSE(set.config.syntax.colours[4].has_value());
    CHECK(set.config.syntax.background == 0x21252BU);

    const auto wrong = parse(
        "[syntax]\ncomment = \"#12345\"\nstring = \"98c379\"\n"
        "type = \"#gg0000\"\nnumber = 3\nfunction = \"#61afef80\"\n"
        "operator = \"#ffffff\"\n");
    REQUIRE(wrong.problems.size() == 6);
    CHECK(wrong.problems[0] ==
          "test.toml:2:11: 'syntax.comment': \"#12345\" is not a colour \"#rrggbb\"; using the "
          "theme's");
    CHECK(contains(wrong.problems[1], "'syntax.string': \"98c379\" is not a colour"));
    CHECK(contains(wrong.problems[2], "'syntax.type': \"#gg0000\" is not a colour"));
    CHECK(contains(wrong.problems[3], "'syntax.number' must be a colour \"#rrggbb\", got"));
    CHECK(contains(wrong.problems[4], "'syntax.function': \"#61afef80\" is not a colour"));
    CHECK(contains(wrong.problems[5], "unknown key 'syntax.operator'"));
    for (const auto& colour : wrong.config.syntax.colours) {
        CHECK_FALSE(colour.has_value());
    }
}

TEST_CASE("render: software accepts true or false, rejects wrong types and unknown keys") {
    CHECK_FALSE(parse("").config.render.software);

    const auto enabled = parse("[render]\nsoftware = true\n");
    CHECK(enabled.problems.empty());
    CHECK(enabled.config.render.software);

    const auto disabled = parse("[render]\nsoftware = false\n");
    CHECK(disabled.problems.empty());
    CHECK_FALSE(disabled.config.render.software);

    const auto dotted = parse("render.software = true\n");
    CHECK(dotted.problems.empty());
    CHECK(dotted.config.render.software);

    for (const std::string_view value : {"\"true\"", "1", "[]"}) {
        const auto bad = parse("[render]\nsoftware = " + std::string{value} + "\n");
        CAPTURE(value);
        REQUIRE(bad.problems.size() == 1);
        CHECK(contains(bad.problems[0], "'render.software' must be true or false"));
        CHECK_FALSE(bad.config.render.software);
    }

    const auto unknown = parse("[render]\nbackend = \"cpu\"\n");
    REQUIRE(unknown.problems.size() == 1);
    CHECK(contains(unknown.problems[0], "unknown key 'render.backend'"));

    const auto not_table = parse("render = true\n");
    REQUIRE(not_table.problems.size() == 1);
    CHECK(contains(not_table.problems[0], "'render' must be a section ([render])"));
}

namespace {

bool is_key_identifier(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

// Extracts every (section, name) pair declared in docs/config.example.toml (both active lines and
// commented "# key = ..." examples, plus "# [[action]]" as ("action", "")). The mapped bool is
// true when the key is active (uncommented) in the example file.
std::map<std::pair<std::string, std::string>, bool> extract_example_keys(std::string_view text) {
    std::map<std::pair<std::string, std::string>, bool> found;
    std::string section;
    bool in_table_array = false;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t end = text.find('\n', pos);
        std::string_view line =
            end == std::string_view::npos ? text.substr(pos) : text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with('[') && !line.starts_with("[[") && line.ends_with(']')) {
            const std::string_view name = line.substr(1, line.size() - 2);
            if (is_key_identifier(name)) {
                section = std::string{name};
                in_table_array = false;
            }
        } else if (line.starts_with("# [[") && line.ends_with("]]")) {
            const std::string_view name = line.substr(4, line.size() - 6);
            if (is_key_identifier(name)) {
                section = std::string{name};
                in_table_array = true;
                found.emplace(std::pair{section, std::string{}}, false);
            }
        } else if (!section.empty() && !in_table_array) {
            bool active = false;
            std::string_view body = line;
            if (line.starts_with("# ")) {
                body.remove_prefix(2);
            } else if (!line.empty() && line.front() != '#') {
                active = true;
            } else {
                body = {};
            }
            if (const std::size_t eq = body.find(" = "); eq != std::string_view::npos) {
                const std::string_view key = body.substr(0, eq);
                if (is_key_identifier(key)) {
                    found.emplace(std::pair{section, std::string{key}}, active);
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        pos = end + 1;
    }
    return found;
}

}  // namespace

TEST_CASE("config keys table matches config.example.toml and Config defaults") {
    const TextFile raw = read_text_file(NORDEND_EXAMPLE_CONFIG);
    REQUIRE(raw.exists);
    REQUIRE(raw.error.empty());

    const ConfigResult example_result = load_config(NORDEND_EXAMPLE_CONFIG);
    REQUIRE(example_result.from_file);
    CHECK(example_result.problems.empty());

    const auto example_keys = extract_example_keys(raw.text);
    const auto table = config_keys();

    for (const auto& [pair, active] : example_keys) {
        CAPTURE(pair.first);
        CAPTURE(pair.second);
        CAPTURE(active);
        CHECK(find_config_key(pair.first, pair.second) != nullptr);
        CHECK(has_config_section(pair.first));
    }
    CHECK(example_keys.size() == table.size());
    CHECK(table.size() == static_cast<std::size_t>(ConfigKeyId::count));
    CHECK(config_section_count() == 14);

    // Entries belonging to the same section form one contiguous block.
    std::set<std::string_view> finished_sections;
    std::string_view current_section;
    for (const ConfigKey& key : table) {
        if (key.section != current_section) {
            if (!current_section.empty()) {
                finished_sections.insert(current_section);
            }
            CHECK_FALSE(finished_sections.contains(key.section));
            current_section = key.section;
        }
    }

    const Config defaults;
    const Config& example = example_result.config;

    for (const ConfigKey& key : table) {
        CAPTURE(key.section);
        CAPTURE(key.name);
        const auto it = example_keys.find({std::string{key.section}, std::string{key.name}});
        REQUIRE(it != example_keys.end());
        CHECK(find_config_key(key.section, key.name) == &key);
        CHECK(has_config_section(key.section));

        const bool expect_active = key.scalar && !key.optional;
        CHECK(it->second == expect_active);

        switch (key.id) {
            case ConfigKeyId::font_family:
                CHECK(defaults.font.family == key.default_string);
                CHECK(example.font.family == key.default_string);
                CHECK_FALSE(key.optional);
                CHECK_FALSE(key.live);
                break;
            case ConfigKeyId::font_monospace:
                CHECK(defaults.font.monospace == key.default_string);
                CHECK(example.font.monospace == key.default_string);
                CHECK_FALSE(key.optional);
                CHECK_FALSE(key.live);
                break;
            case ConfigKeyId::font_size:
                CHECK(defaults.font.size == key.default_float);
                CHECK(example.font.size == key.default_float);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::pointer_double_click_ms:
                CHECK(defaults.pointer.double_click_ms == key.default_int);
                CHECK(example.pointer.double_click_ms == key.default_int);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::pointer_double_click_distance:
                CHECK(defaults.pointer.double_click_distance == key.default_int);
                CHECK(example.pointer.double_click_distance == key.default_int);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::window_title_bar:
                CHECK(defaults.window.title_bar == Config::Window::kDefaultTitleBar);
                CHECK(defaults.window.title_bar == Config::Window::TitleBar::integrated);
                CHECK(example.window.title_bar == Config::Window::TitleBar::integrated);
                CHECK(key.default_string == "integrated");
                CHECK(key.enum_value(0) == "integrated");
                CHECK(key.enum_value(1) == "compositor");
                CHECK(key.enum_value(2).empty());
                CHECK_FALSE(key.optional);
                CHECK_FALSE(key.live);
                break;
            case ConfigKeyId::window_background_opacity:
                CHECK(defaults.window.background_opacity == key.default_float);
                CHECK(example.window.background_opacity == key.default_float);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::window_corner_radius:
                CHECK(defaults.window.corner_radius == key.default_int);
                CHECK(example.window.corner_radius == key.default_int);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::window_activate_existing:
                CHECK(defaults.window.activate_existing == key.default_bool);
                CHECK(example.window.activate_existing == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK_FALSE(key.live);
                break;
            case ConfigKeyId::icon_follow_accent:
                CHECK(defaults.icon.follow_accent == key.default_bool);
                CHECK(example.icon.follow_accent == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::terminal_program:
                CHECK(defaults.terminal.program == key.default_string);
                CHECK(example.terminal.program == key.default_string);
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::terminal_args:
                CHECK(defaults.terminal.args.empty());
                CHECK(example.terminal.args.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::open_programs:
                CHECK(defaults.open.programs == key.default_bool);
                CHECK(example.open.programs == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::view_per_folder:
                CHECK(defaults.view.per_folder == key.default_bool);
                CHECK(example.view.per_folder == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::view_scrollbar_always_visible:
                CHECK(defaults.view.scrollbar_always_visible == key.default_bool);
                CHECK(example.view.scrollbar_always_visible == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::view_split_view:
                CHECK(defaults.view.split_view == key.default_bool);
                CHECK(example.view.split_view == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::view_open_on_drag:
                CHECK(defaults.view.open_on_drag == key.default_bool);
                CHECK(example.view.open_on_drag == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::view_alternate_rows:
                CHECK(defaults.view.alternate_rows == key.default_bool);
                CHECK(example.view.alternate_rows == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_keyword:
                CHECK_FALSE(defaults.syntax.colours.at(0).has_value());
                CHECK_FALSE(example.syntax.colours.at(0).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_type:
                CHECK_FALSE(defaults.syntax.colours.at(1).has_value());
                CHECK_FALSE(example.syntax.colours.at(1).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_string:
                CHECK_FALSE(defaults.syntax.colours.at(2).has_value());
                CHECK_FALSE(example.syntax.colours.at(2).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_number:
                CHECK_FALSE(defaults.syntax.colours.at(3).has_value());
                CHECK_FALSE(example.syntax.colours.at(3).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_comment:
                CHECK_FALSE(defaults.syntax.colours.at(4).has_value());
                CHECK_FALSE(example.syntax.colours.at(4).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_function:
                CHECK_FALSE(defaults.syntax.colours.at(5).has_value());
                CHECK_FALSE(example.syntax.colours.at(5).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_added:
                CHECK_FALSE(defaults.syntax.colours.at(6).has_value());
                CHECK_FALSE(example.syntax.colours.at(6).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_removed:
                CHECK_FALSE(defaults.syntax.colours.at(7).has_value());
                CHECK_FALSE(example.syntax.colours.at(7).has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::syntax_background:
                CHECK_FALSE(defaults.syntax.background.has_value());
                CHECK_FALSE(example.syntax.background.has_value());
                CHECK(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::sidebar_tree:
                CHECK(defaults.sidebar.tree == key.default_bool);
                CHECK(example.sidebar.tree == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::sidebar_places_order:
                CHECK(defaults.sidebar.places_order.empty());
                CHECK(example.sidebar.places_order.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::sidebar_places_hidden:
                CHECK(defaults.sidebar.places_hidden.empty());
                CHECK(example.sidebar.places_hidden.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::sidebar_drives_order:
                CHECK(defaults.sidebar.drives_order.empty());
                CHECK(example.sidebar.drives_order.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::sidebar_drives_hidden:
                CHECK(defaults.sidebar.drives_hidden.empty());
                CHECK(example.sidebar.drives_hidden.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::thumbnails_skip:
                CHECK(defaults.thumbnails.skip.empty());
                CHECK(example.thumbnails.skip.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::thumbnails_skip_removable:
                CHECK(defaults.thumbnails.skip_removable == key.default_bool);
                CHECK(example.thumbnails.skip_removable == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::network_disconnect_on_quit:
                CHECK(defaults.network.disconnect_on_quit == key.default_bool);
                CHECK(example.network.disconnect_on_quit == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::notifications_long_operations:
                CHECK(defaults.notifications.long_operations == key.default_bool);
                CHECK(example.notifications.long_operations == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::render_software:
                CHECK(defaults.render.software == key.default_bool);
                CHECK(example.render.software == key.default_bool);
                CHECK_FALSE(key.optional);
                CHECK_FALSE(key.live);
                break;
            case ConfigKeyId::action:
                CHECK(defaults.actions.empty());
                CHECK(example.actions.empty());
                CHECK_FALSE(key.scalar);
                CHECK_FALSE(key.optional);
                CHECK(key.live);
                break;
            case ConfigKeyId::count:
                FAIL("sentinel ConfigKeyId::count must not appear in table");
                break;
        }
    }

    CHECK(find_config_key("unknown", "key") == nullptr);
    CHECK(find_config_key("font", "unknown") == nullptr);
    CHECK(find_config_key("sidebar", "devices_order") == nullptr);
    CHECK(find_config_key("sidebar", "devices_hidden") == nullptr);
    CHECK_FALSE(has_config_section("colours"));
}

TEST_CASE("config keys table validators, steps, ranges and enums match the parser") {
    std::size_t checked_ints = 0;
    std::size_t checked_floats = 0;
    std::size_t checked_enums = 0;
    std::size_t checked_strings = 0;
    std::size_t checked_colors = 0;

    for (const ConfigKey& key : config_keys()) {
        CAPTURE(key.section);
        CAPTURE(key.name);

        if (key.type == ConfigKeyType::integer) {
            ++checked_ints;
            CHECK(key.int_step > 0);
            CHECK(key.int_step <= key.int_max - key.int_min);
            CHECK(key.float_step == 0.0);
            for (const std::int64_t ok : {
                     static_cast<std::int64_t>(key.int_min),
                     static_cast<std::int64_t>(key.default_int),
                     static_cast<std::int64_t>(key.int_max),
                 }) {
                CHECK(key.accepts_int(ok));
                const std::string doc = std::format("[{}]\n{} = {}\n", key.section, key.name, ok);
                CHECK(parse(doc).problems.empty());
            }
            for (const std::int64_t bad : {
                     static_cast<std::int64_t>(key.int_min) - 1,
                     static_cast<std::int64_t>(key.int_max) + 1,
                 }) {
                CHECK_FALSE(key.accepts_int(bad));
                const std::string doc = std::format("[{}]\n{} = {}\n", key.section, key.name, bad);
                CHECK(parse(doc).problems.size() == 1);
            }
        } else if (key.type == ConfigKeyType::floating) {
            ++checked_floats;
            CHECK(key.int_step == 0);
            CHECK(key.float_step > 0.0);
            CHECK(key.float_step <= key.float_max - key.float_min);
            for (const double ok : {
                     key.float_min,
                     static_cast<double>(key.default_float),
                     key.float_max,
                 }) {
                CHECK(key.accepts_float(ok));
                const std::string doc = std::format("[{}]\n{} = {:g}\n", key.section, key.name, ok);
                CHECK(parse(doc).problems.empty());
            }
            for (const double bad : {
                     key.float_min - 0.1,
                     key.float_max + 0.1,
                 }) {
                CHECK_FALSE(key.accepts_float(bad));
                const std::string doc =
                    std::format("[{}]\n{} = {:g}\n", key.section, key.name, bad);
                CHECK(parse(doc).problems.size() == 1);
            }
            CHECK_FALSE(key.accepts_float(std::numeric_limits<double>::quiet_NaN()));
            CHECK_FALSE(key.accepts_float(std::numeric_limits<double>::infinity()));
            CHECK_FALSE(key.accepts_float(-std::numeric_limits<double>::infinity()));
            for (const std::string_view special : {"nan", "inf", "-inf"}) {
                const std::string doc =
                    std::format("[{}]\n{} = {}\n", key.section, key.name, special);
                CHECK(parse(doc).problems.size() == 1);
            }
        } else if (key.type == ConfigKeyType::enumeration) {
            ++checked_enums;
            CHECK(key.int_step == 0);
            CHECK(key.float_step == 0.0);
            for (const std::string_view ok : key.enum_values) {
                CHECK(key.enum_index(ok) != std::string_view::npos);
                const std::string doc =
                    std::format("[{}]\n{} = \"{}\"\n", key.section, key.name, ok);
                CHECK(parse(doc).problems.empty());
            }
            for (const std::string_view bad : {"", "unknown", "INTEGRATED"}) {
                CHECK(key.enum_index(bad) == std::string_view::npos);
                const std::string doc =
                    std::format("[{}]\n{} = \"{}\"\n", key.section, key.name, bad);
                CHECK(parse(doc).problems.size() == 1);
            }
        } else if (key.type == ConfigKeyType::string) {
            ++checked_strings;
            CHECK(key.int_step == 0);
            CHECK(key.float_step == 0.0);
            CHECK(key.accepts_string("value"));
            CHECK(parse(std::format("[{}]\n{} = \"value\"\n", key.section, key.name))
                      .problems.empty());
            CHECK_FALSE(key.accepts_string(""));
            CHECK(parse(std::format("[{}]\n{} = \"\"\n", key.section, key.name)).problems.size() ==
                  1);
        } else if (key.type == ConfigKeyType::color) {
            ++checked_colors;
            CHECK(key.int_step == 0);
            CHECK(key.float_step == 0.0);
            for (const auto& [hex, expected] :
                 std::initializer_list<std::pair<std::string_view, std::uint32_t>>{
                     {"#000000", 0x000000U},
                     {"#C678dd", 0xC678DDU},
                     {"#ffffff", 0xFFFFFFU},
                 }) {
                std::uint32_t rgb = 0;
                CHECK(key.accepts_color(hex));
                CHECK(key.parse_color(hex, rgb));
                CHECK(rgb == expected);
                CHECK(parse(std::format("[{}]\n{} = \"{}\"\n", key.section, key.name, hex))
                          .problems.empty());
            }
            for (const std::string_view bad :
                 {"", "#12345", "98c379", "#gg0000", "#61afef80", "#+12345", "#-12345"}) {
                std::uint32_t rgb = 0x123456U;
                CHECK_FALSE(key.accepts_color(bad));
                CHECK_FALSE(key.parse_color(bad, rgb));
                CHECK(rgb == 0x123456U);
                CHECK(parse(std::format("[{}]\n{} = \"{}\"\n", key.section, key.name, bad))
                          .problems.size() == 1);
            }
        } else {
            CHECK(key.int_step == 0);
            CHECK(key.float_step == 0.0);
        }
    }

    CHECK(checked_ints == 3);
    CHECK(checked_floats == 2);
    CHECK(checked_enums == 1);
    CHECK(checked_strings == 3);
    CHECK(checked_colors == 9);

    CHECK(config_key(ConfigKeyId::font_size).float_step == 0.5);
    CHECK(config_key(ConfigKeyId::window_background_opacity).float_step == 0.05);
    CHECK(config_key(ConfigKeyId::pointer_double_click_ms).int_step == 50);
    CHECK(config_key(ConfigKeyId::pointer_double_click_distance).int_step == 1);
    CHECK(config_key(ConfigKeyId::window_corner_radius).int_step == 1);
}

TEST_CASE("config keys table: double float bounds and overlay enum preservation") {
    static_assert(std::is_same_v<decltype(ConfigKey::float_min), double>);
    static_assert(std::is_same_v<decltype(ConfigKey::float_max), double>);
    static_assert(std::is_same_v<decltype(ConfigKey::float_step), double>);

    // Non-binary fractional bounds must not reject their exact double boundary values.
    constexpr ConfigKey fractional =
        ConfigKey::make_float(ConfigKeyId::font_size, "test", "ratio", 0.5F, 0.1, 0.9, 0.1, true,
                              "Fractional range test");
    CHECK(fractional.accepts_float(0.1));
    CHECK(fractional.accepts_float(0.9));
    CHECK_FALSE(fractional.accepts_float(0.0999));
    CHECK_FALSE(fractional.accepts_float(0.9001));

    // Overlaying a bad enum value preserves the prior Config value (as read_bool/int/string do).
    Config base;
    base.window.title_bar = Config::Window::TitleBar::compositor;
    for (const std::string_view bad : {
             "[window]\ntitle_bar = \"none\"\n",
             "[window]\ntitle_bar = 3\n",
             "[window]\ntitle_bar = \"\"\n",
         }) {
        CAPTURE(bad);
        const ConfigResult result = parse_config(bad, "overlay.toml", base);
        REQUIRE(result.problems.size() == 1);
        CHECK(contains(result.problems.at(0), "; using \"compositor\""));
        CHECK(result.config.window.title_bar == Config::Window::TitleBar::compositor);
    }

    const ConfigResult overridden =
        parse_config("[window]\ntitle_bar = \"integrated\"\n", "overlay.toml", base);
    CHECK(overridden.problems.empty());
    CHECK(overridden.config.window.title_bar == Config::Window::TitleBar::integrated);
}

TEST_CASE("settings overlay: path derivation follows config.toml and XDG/HOME") {
    CHECK(settings_overlay_path({}).empty());
    CHECK(settings_overlay_path("/tmp/dir/").empty());
    CHECK(settings_overlay_path("/").empty());
    CHECK(settings_overlay_path(".").empty());
    CHECK(settings_overlay_path("..").empty());
    CHECK(settings_overlay_path("/tmp/dir/.").empty());
    CHECK(settings_overlay_path("/tmp/dir/..").empty());
    CHECK(settings_overlay_path("/etc/nordend/config.toml") == "/etc/nordend/settings.toml");
    CHECK(settings_overlay_path("/tmp/custom/my.toml") == "/tmp/custom/settings.toml");
    CHECK(settings_overlay_path("config.toml") == "settings.toml");

    CHECK_FALSE(set_setting(".", ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)));
    CHECK_FALSE(
        set_setting("/tmp/dir/..", ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)));
    CHECK_FALSE(unset_setting("/tmp/dir/.", ConfigKeyId::sidebar_tree));
    CHECK_FALSE(reset_settings("/tmp/dir/.."));

    const ScopedEnv home{"HOME", "/home/someone"};
    {
        const ScopedEnv xdg{"XDG_CONFIG_HOME", "/tmp/xdg"};
        CHECK(default_settings_path() == "/tmp/xdg/nordend/settings.toml");
    }
    {
        const ScopedEnv xdg{"XDG_CONFIG_HOME", nullptr};
        CHECK(default_settings_path() == "/home/someone/.config/nordend/settings.toml");
        const ScopedEnv no_home{"HOME", nullptr};
        CHECK(default_settings_path().empty());
    }
}

TEST_CASE("settings overlay: load order, non-scalar rejection, unknown keys and messages") {
    const TempDir dir;
    const std::filesystem::path cfg_path = dir.write("config.toml", R"(
[font]
family = "Inter"
size = 15

[window]
corner_radius = 6
title_bar = "compositor"

[terminal]
program = "ghostty"
args = ["--gtk-single-instance=false"]

[syntax]
keyword = "#c678dd"

[sidebar]
tree = false
places_hidden = ["music"]

[thumbnails]
skip = ["~/Private"]

[[action]]
name = "Test"
exec = "echo %F"
)");
    const std::filesystem::path ovl_path = dir.write("settings.toml", R"(
[font]
size = 18.5
unknown_key = 1

[window]
corner_radius = 2

[terminal]
program = "foot"
args = ["--maximized"]

[syntax]
keyword = "not-a-colour"
type = 42
string = "#98c379"

[sidebar]
tree = true
places_order = ["downloads"]
devices_order = ["/mnt/a"]

[thumbnails]
skip = ["/srv/vault"]
skip_removable = false

[unknown_section]
x = true

[[action]]
name = "Bad"
exec = "false"
)");

    const ConfigResult loaded = load_config(cfg_path);
    CHECK(loaded.from_file);
    CHECK(loaded.config_present);
    CHECK(loaded.from_overlay);
    CHECK(loaded.overlay_present);
    CHECK(loaded.overlay_problems == loaded.problems.size());

    // Scalar overrides from settings.toml win over config.toml.
    CHECK(loaded.config.font.size == 18.5F);
    CHECK(loaded.config.window.corner_radius == 2);
    CHECK(loaded.config.terminal.program == "foot");
    CHECK(loaded.config.syntax.colours.at(2) == 0x98C379U);
    CHECK(loaded.config.sidebar.tree);
    CHECK_FALSE(loaded.config.thumbnails.skip_removable);

    // Keys untouched by settings.toml, invalid values, and non-scalar keys stay from config.toml.
    CHECK(loaded.config.font.family == "Inter");
    CHECK(loaded.config.window.title_bar == Config::Window::TitleBar::compositor);
    CHECK(loaded.config.terminal.args == std::vector<std::string>{"--gtk-single-instance=false"});
    CHECK(loaded.config.syntax.colours.at(0) == 0xC678DDU);
    CHECK_FALSE(loaded.config.syntax.colours.at(1).has_value());
    CHECK(loaded.config.sidebar.places_order.empty());
    CHECK(loaded.config.sidebar.places_hidden == std::vector<std::string>{"music"});
    CHECK(loaded.config.sidebar.drives_order.empty());
    CHECK(loaded.config.thumbnails.skip == std::vector<std::string>{"~/Private"});
    REQUIRE(loaded.config.actions.size() == 1);
    CHECK(loaded.config.actions.at(0).name == "Test");

    // Every problem carries settings.toml as its source file, and read_hex reports the kept colour.
    auto has_problem = [&](std::string_view needle) {
        return std::ranges::any_of(loaded.problems, [&](const std::string& p) {
            return p.starts_with(ovl_path.string() + ":") && contains(p, needle);
        });
    };
    CHECK(has_problem("unknown key 'font.unknown_key'"));
    CHECK(has_problem("'terminal.args' is only allowed in config.toml"));
    CHECK(
        has_problem("'syntax.keyword': \"not-a-colour\" is not a colour \"#rrggbb\"; using "
                    "\"#c678dd\""));
    CHECK(
        has_problem("'syntax.type' must be a colour \"#rrggbb\", got an integer; using the "
                    "theme's"));
    CHECK(has_problem("'sidebar.places_order' is only allowed in config.toml"));
    CHECK(has_problem("unknown key 'sidebar.devices_order'"));
    CHECK(has_problem("'thumbnails.skip' is only allowed in config.toml"));
    CHECK(has_problem("unknown section or key 'unknown_section'"));
    CHECK(has_problem("'action' is only allowed in config.toml"));
}

TEST_CASE("settings overlay: syntax error keeps config.toml values and reports both sources") {
    const TempDir dir;
    const std::filesystem::path cfg_path = dir.write("config.toml", R"(
[font]
family = "Inter"
size = 16
bad_key = 1
)");
    const std::filesystem::path ovl_path =
        dir.write("settings.toml", "[font]\nsize = 20\nbroken = = 1\n");

    const ConfigResult loaded = load_config(cfg_path);
    CHECK(loaded.from_file);
    CHECK(loaded.overlay_present);
    CHECK_FALSE(loaded.from_overlay);
    CHECK(loaded.config.font.family == "Inter");
    CHECK(loaded.config.font.size == 16.0F);
    REQUIRE(loaded.problems.size() == 2);
    CHECK(loaded.overlay_problems == 1);
    CHECK(loaded.problems.at(0).starts_with(cfg_path.string() + ":"));
    CHECK(contains(loaded.problems.at(0), "unknown key 'font.bad_key'"));
    CHECK(loaded.problems.at(1).starts_with(ovl_path.string() + ":"));
    CHECK(contains(loaded.problems.at(1), "config.toml values kept"));
    CHECK_FALSE(contains(loaded.problems.at(1), "using defaults"));

    // Overlay alone (missing config.toml) still applies.
    const TempDir only_overlay;
    only_overlay.write("settings.toml", "[window]\ncorner_radius = 4\n");
    const ConfigResult standalone = load_config(only_overlay.path / "config.toml");
    CHECK_FALSE(standalone.config_present);
    CHECK_FALSE(standalone.from_file);
    CHECK(standalone.overlay_present);
    CHECK(standalone.from_overlay);
    CHECK(standalone.problems.empty());
    CHECK(standalone.config.window.corner_radius == 4);

    // Passing settings.toml itself as --config does not load it twice as an overlay.
    const ConfigResult self = load_config(only_overlay.path / "settings.toml");
    CHECK(self.from_file);
    CHECK_FALSE(self.overlay_present);
    CHECK(self.problems.empty());
    CHECK(self.config.window.corner_radius == 4);
}

TEST_CASE("settings overlay: read_hex reports kept config.toml colour on wrong type too") {
    Config base;
    base.syntax.colours.at(0) = 0x1234ABU;
    const ConfigResult result =
        parse_config("[syntax]\nkeyword = 7\n", "settings.toml", base, ConfigMode::overlay);
    REQUIRE(result.problems.size() == 1);
    CHECK(result.problems.at(0) ==
          "settings.toml:2:11: 'syntax.keyword' must be a colour \"#rrggbb\", got an integer; "
          "using \"#1234ab\"");
    CHECK(result.config.syntax.colours.at(0) == 0x1234ABU);
}

TEST_CASE("settings overlay: validation rejects bad types, bounds, UTF-8, controls and arrays") {
    CHECK_FALSE(validate_setting(ConfigKeyId::terminal_args, SettingValue::from_string("x")));
    CHECK_FALSE(validate_setting(ConfigKeyId::action, SettingValue::from_bool(true)));
    CHECK_FALSE(validate_setting(ConfigKeyId::count, SettingValue::from_bool(true)));

    // Type mismatches.
    CHECK_FALSE(validate_setting(ConfigKeyId::font_size, SettingValue::from_int(13)));
    CHECK_FALSE(validate_setting(ConfigKeyId::window_corner_radius, SettingValue::from_float(12)));
    CHECK_FALSE(validate_setting(ConfigKeyId::sidebar_tree, SettingValue::from_int(1)));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::window_title_bar, SettingValue::from_string("compositor")));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::syntax_keyword, SettingValue::from_string("#112233")));

    // Numeric bounds and special floats.
    CHECK_FALSE(validate_setting(ConfigKeyId::window_corner_radius, SettingValue::from_int(-1)));
    CHECK_FALSE(validate_setting(ConfigKeyId::window_corner_radius, SettingValue::from_int(25)));
    CHECK_FALSE(validate_setting(ConfigKeyId::font_size, SettingValue::from_float(7.5)));
    CHECK_FALSE(validate_setting(ConfigKeyId::font_size, SettingValue::from_float(32.5)));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::window_background_opacity,
                         SettingValue::from_float(std::numeric_limits<double>::quiet_NaN())));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::window_background_opacity,
                         SettingValue::from_float(std::numeric_limits<double>::infinity())));

    // Enum values.
    CHECK(validate_setting(ConfigKeyId::window_title_bar, SettingValue::from_enum("compositor")));
    CHECK_FALSE(validate_setting(ConfigKeyId::window_title_bar, SettingValue::from_enum("none")));
    CHECK_FALSE(validate_setting(ConfigKeyId::window_title_bar, SettingValue::from_enum("")));

    // Colours.
    CHECK(validate_setting(ConfigKeyId::syntax_keyword, SettingValue::from_color(0x000000U)));
    CHECK(validate_setting(ConfigKeyId::syntax_keyword, SettingValue::from_color(0xFFFFFFU)));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::syntax_keyword, SettingValue::from_color(0x1000000U)));

    // Strings: empty (even for optional terminal.program), invalid UTF-8, and control characters.
    CHECK_FALSE(validate_setting(ConfigKeyId::font_family, SettingValue::from_string("")));
    CHECK_FALSE(validate_setting(ConfigKeyId::terminal_program, SettingValue::from_string("")));
    CHECK_FALSE(validate_setting(ConfigKeyId::font_family, SettingValue::from_string("\xFF")));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::font_family, SettingValue::from_string("\xED\xA0\x80")));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::font_family, SettingValue::from_string("Inter\nBold")));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::font_family, SettingValue::from_string("Inter\tBold")));
    CHECK_FALSE(
        validate_setting(ConfigKeyId::font_family, SettingValue::from_string("Inter\rBold")));
    CHECK_FALSE(validate_setting(ConfigKeyId::font_family, SettingValue::from_string("Inter\x7f")));
    CHECK_FALSE(validate_setting(ConfigKeyId::font_family,
                                 SettingValue::from_string(std::string{"Inter\0Bold", 10})));

    // Overlay parser also rejects control characters in strings while preserving base.
    Config base;
    base.font.family = "Inter";
    const ConfigResult ctrl = parse_config("[font]\nfamily = \"Bad\\nFont\"\n", "settings.toml",
                                           base, ConfigMode::overlay);
    REQUIRE(ctrl.problems.size() == 1);
    CHECK(contains(ctrl.problems.at(0), "control characters"));
    CHECK(ctrl.config.font.family == "Inter");
}

TEST_CASE("settings overlay: serialization order, escaping and round-trip") {
    SettingsOverlay overlay;
    // Insert out of table order to verify emission follows kConfigKeys order.
    REQUIRE(overlay.set(ConfigKeyId::render_software, SettingValue::from_bool(true)));
    REQUIRE(overlay.set(ConfigKeyId::window_corner_radius, SettingValue::from_int(0)));
    REQUIRE(overlay.set(ConfigKeyId::window_background_opacity, SettingValue::from_float(0.75)));
    REQUIRE(overlay.set(ConfigKeyId::window_title_bar, SettingValue::from_enum("compositor")));
    REQUIRE(overlay.set(ConfigKeyId::syntax_background, SettingValue::from_color(0x0102ABU)));
    REQUIRE(overlay.set(ConfigKeyId::font_size, SettingValue::from_float(13.5)));
    REQUIRE(overlay.set(ConfigKeyId::font_family,
                        SettingValue::from_string(R"(Żółć "Quoted" \Back\slash\ 日本語)")));
    REQUIRE(overlay.set(ConfigKeyId::font_monospace, SettingValue::from_string(R"(Jet\ "Mono"")")));
    REQUIRE(overlay.set(ConfigKeyId::terminal_program, SettingValue::from_string("/bin/\"term\"")));

    const auto formatted = format_settings_overlay(overlay);
    REQUIRE(formatted.has_value());
    CHECK(formatted->starts_with("# Written by Nordend's settings panel."));
    CHECK(contains(*formatted, "Reset"));

    // Sections appear in kConfigKeys order: [font] < [window] < [terminal] < [syntax] < [render].
    const std::size_t p_font = formatted->find("[font]");
    const std::size_t p_win = formatted->find("[window]");
    const std::size_t p_term = formatted->find("[terminal]");
    const std::size_t p_syn = formatted->find("[syntax]");
    const std::size_t p_ren = formatted->find("[render]");
    REQUIRE(p_font != std::string::npos);
    REQUIRE(p_win != std::string::npos);
    REQUIRE(p_term != std::string::npos);
    REQUIRE(p_syn != std::string::npos);
    REQUIRE(p_ren != std::string::npos);
    CHECK(p_font < p_win);
    CHECK(p_win < p_term);
    CHECK(p_term < p_syn);
    CHECK(p_syn < p_ren);

    // Round-trip via both parse_settings_overlay and parse_config(..., overlay).
    const SettingsOverlayResult reparsed = parse_settings_overlay(*formatted, "settings.toml");
    CHECK(reparsed.from_file);
    CHECK(reparsed.problems.empty());
    CHECK(reparsed.overlay == overlay);

    const ConfigResult applied_via_parser =
        parse_config(*formatted, "settings.toml", Config{}, ConfigMode::overlay);
    CHECK(applied_via_parser.from_file);
    CHECK(applied_via_parser.problems.empty());

    Config applied_directly;
    apply_settings_overlay(overlay, applied_directly);
    CHECK(applied_via_parser.config.font.family == applied_directly.font.family);
    CHECK(applied_via_parser.config.font.monospace == applied_directly.font.monospace);
    CHECK(applied_via_parser.config.font.size == applied_directly.font.size);
    CHECK(applied_via_parser.config.window.title_bar == applied_directly.window.title_bar);
    CHECK(applied_via_parser.config.window.background_opacity ==
          applied_directly.window.background_opacity);
    CHECK(applied_via_parser.config.window.corner_radius == applied_directly.window.corner_radius);
    CHECK(applied_via_parser.config.terminal.program == applied_directly.terminal.program);
    CHECK(applied_via_parser.config.syntax == applied_directly.syntax);
    CHECK(applied_via_parser.config.render.software == applied_directly.render.software);
}

TEST_CASE("settings overlay: atomic writes, permissions, symlinks, external edits, errors, reset") {
    namespace fs = std::filesystem;
    const TempDir dir;
    const fs::path cfg_path = dir.write("config.toml", "[font]\nsize = 14\n");
    const fs::path ovl_path = settings_overlay_path(cfg_path);

    // New file created with 0600 permissions.
    REQUIRE(set_setting(ovl_path, ConfigKeyId::font_size, SettingValue::from_float(17.5)));
    REQUIRE(fs::exists(ovl_path));
    CHECK((fs::status(ovl_path).permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write));
    CHECK(load_config(cfg_path).config.font.size == 17.5F);

    // Existing file preserves its mode (e.g. 0644).
    fs::permissions(ovl_path, fs::perms::owner_read | fs::perms::owner_write |
                                  fs::perms::group_read | fs::perms::others_read);
    REQUIRE(set_setting(ovl_path, ConfigKeyId::window_corner_radius, SettingValue::from_int(4)));
    CHECK((fs::status(ovl_path).permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
           fs::perms::others_read));

    // Concurrent external edit to settings.toml is preserved when another key is written.
    {
        std::string external = read_text_file(ovl_path).text;
        external += "\n[sidebar]\ntree = true\n";
        dir.write("settings.toml", external);
    }
    REQUIRE(set_setting(ovl_path, ConfigKeyId::open_programs, SettingValue::from_bool(false)));
    const SettingsOverlayResult after_ext = load_settings_overlay(ovl_path);
    CHECK(after_ext.from_file);
    CHECK(after_ext.problems.empty());
    CHECK(after_ext.overlay.contains(ConfigKeyId::font_size));
    CHECK(after_ext.overlay.contains(ConfigKeyId::window_corner_radius));
    CHECK(after_ext.overlay.contains(ConfigKeyId::sidebar_tree));
    CHECK(after_ext.overlay.contains(ConfigKeyId::open_programs));

    // Unsetting one key leaves the others intact; resetting deletes the file.
    REQUIRE(unset_setting(ovl_path, ConfigKeyId::font_size));
    CHECK(load_config(cfg_path).config.font.size == 14.0F);
    CHECK(load_config(cfg_path).config.sidebar.tree);
    REQUIRE(reset_settings(ovl_path));
    CHECK_FALSE(fs::exists(ovl_path));
    CHECK(reset_settings(ovl_path).has_value());  // idempotent when absent
    CHECK(unset_setting(ovl_path, ConfigKeyId::font_size).has_value());
    CHECK_FALSE(fs::exists(ovl_path));

    // Unsetting the last key in a regular file removes the file.
    REQUIRE(set_setting(ovl_path, ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)));
    REQUIRE(fs::exists(ovl_path));
    REQUIRE(unset_setting(ovl_path, ConfigKeyId::sidebar_tree));
    CHECK_FALSE(fs::exists(ovl_path));

    // Broken existing file: set_setting and unset_setting refuse and leave it untouched.
    const std::string broken = "[font]\nsize = = 15\n";
    dir.write("settings.toml", broken);
    CHECK_FALSE(set_setting(ovl_path, ConfigKeyId::font_size, SettingValue::from_float(16.0)));
    CHECK_FALSE(unset_setting(ovl_path, ConfigKeyId::font_size));
    CHECK(read_text_file(ovl_path).text == broken);
    REQUIRE(reset_settings(ovl_path));

    // Symlink chain (Stow-style): target updated atomically, links kept intact.
    fs::create_directories(dir.path / "dotfiles");
    const fs::path target = dir.write("dotfiles/settings.toml", "[sidebar]\ntree = true\n");
    fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
    const fs::path mid = dir.path / "dotfiles" / "mid-settings.toml";
    fs::create_symlink("settings.toml", mid);
    fs::create_symlink("dotfiles/mid-settings.toml", ovl_path);

    REQUIRE(set_setting(ovl_path, ConfigKeyId::window_corner_radius, SettingValue::from_int(0)));
    CHECK(fs::is_symlink(ovl_path));
    CHECK(fs::read_symlink(ovl_path) == "dotfiles/mid-settings.toml");
    CHECK(fs::is_symlink(mid));
    CHECK((fs::status(target).permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read));
    const ConfigResult via_link = load_config(cfg_path);
    CHECK(via_link.config.sidebar.tree);
    CHECK(via_link.config.window.corner_radius == 0);

    // Unsetting the last key through a symlink keeps the symlink intact (empty target).
    REQUIRE(unset_setting(ovl_path, ConfigKeyId::sidebar_tree));
    REQUIRE(unset_setting(ovl_path, ConfigKeyId::window_corner_radius));
    CHECK(fs::is_symlink(ovl_path));
    CHECK(load_settings_overlay(ovl_path).overlay.empty());

    // Dangling symlink fails cleanly without replacing the link.
    fs::remove(ovl_path);
    fs::create_symlink("dotfiles/does-not-exist.toml", ovl_path);
    CHECK_FALSE(set_setting(ovl_path, ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)));
    CHECK(fs::is_symlink(ovl_path));
    fs::remove(ovl_path);

    // Read-only directory: write and reset fail cleanly, existing file untouched.
    if (::geteuid() != 0) {
        const fs::path ro_dir = dir.path / "readonly";
        fs::create_directories(ro_dir);
        const fs::path ro_file = dir.write("readonly/settings.toml", "[sidebar]\ntree = true\n");
        const std::string before = read_text_file(ro_file).text;
        fs::permissions(ro_dir, fs::perms::owner_read | fs::perms::owner_exec);

        const auto write_err =
            set_setting(ro_file, ConfigKeyId::window_corner_radius, SettingValue::from_int(4));
        CHECK_FALSE(write_err.has_value());
        CHECK(read_text_file(ro_file).text == before);

        const auto reset_err = reset_settings(ro_file);
        CHECK_FALSE(reset_err.has_value());
        CHECK(fs::exists(ro_file));

        fs::permissions(ro_dir,
                        fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
    }
}

TEST_CASE("settings overlay: reset preserves symlinks, rejects bad files, uses flock and fsync") {
    namespace fs = std::filesystem;
    const TempDir dir;

    // (2) sync_directory and remove_file_atomically.
    CHECK_FALSE(sync_directory(dir.path));
    CHECK(sync_directory(dir.path / "missing"));
    const fs::path doomed = dir.write("doomed.toml", "x = 1\n");
    CHECK_FALSE(remove_file_atomically(doomed));
    CHECK_FALSE(fs::exists(doomed));
    CHECK_FALSE(remove_file_atomically(doomed));  // ENOENT is ok
    CHECK(remove_file_atomically(dir.path));      // removing a directory fails

    // (3) reset_settings on a symlink clears the target and keeps the link + mode intact.
    fs::create_directories(dir.path / "dotfiles");
    const fs::path target = dir.write("dotfiles/settings.toml", "[sidebar]\ntree = true\n");
    fs::permissions(target, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
    const fs::path link = dir.path / "settings.toml";
    fs::create_symlink("dotfiles/settings.toml", link);

    REQUIRE(reset_settings(link));
    CHECK(fs::is_symlink(link));
    CHECK(fs::read_symlink(link) == "dotfiles/settings.toml");
    CHECK((fs::status(target).permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read));
    CHECK(load_settings_overlay(link).overlay.empty());

    // Dangling symlink: reset_settings fails cleanly without deleting the link.
    fs::remove(link);
    fs::create_symlink("dotfiles/absent.toml", link);
    CHECK_FALSE(reset_settings(link).has_value());
    CHECK(fs::is_symlink(link));
    fs::remove(link);

    // (9) Valid TOML with unknown keys or invalid values: set/unset refuse and leave file intact;
    // reset still removes it.
    const fs::path strict = dir.path / "strict.toml";
    for (const std::string_view content : {
             std::string_view{"[font]\nsize = 15\nfuture_key = 1\n"},
             std::string_view{"[font]\nsize = 999\n"},
             std::string_view{"[terminal]\nargs = [\"-e\"]\n"},
         }) {
        CAPTURE(content);
        dir.write("strict.toml", content);
        const auto set_res =
            set_setting(strict, ConfigKeyId::sidebar_tree, SettingValue::from_bool(true));
        CHECK_FALSE(set_res.has_value());
        CHECK(contains(set_res.error(), "problems"));
        CHECK(read_text_file(strict).text == content);

        const auto unset_res = unset_setting(strict, ConfigKeyId::font_size);
        CHECK_FALSE(unset_res.has_value());
        CHECK(read_text_file(strict).text == content);
    }
    REQUIRE(reset_settings(strict));
    CHECK_FALSE(fs::exists(strict));

    // (1) Concurrent set_setting calls from two threads do not lose updates (flock serialized).
    const fs::path shared = dir.path / "concurrent.toml";
    std::expected<void, std::string> err1;
    std::expected<void, std::string> err2;
    std::thread t1{[&] {
        for (const auto& [id, val] : std::initializer_list<std::pair<ConfigKeyId, SettingValue>>{
                 {ConfigKeyId::font_size, SettingValue::from_float(15.5)},
                 {ConfigKeyId::pointer_double_click_ms, SettingValue::from_int(300)},
                 {ConfigKeyId::window_corner_radius, SettingValue::from_int(4)},
                 {ConfigKeyId::icon_follow_accent, SettingValue::from_bool(false)},
                 {ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)},
             }) {
            if (auto r = set_setting(shared, id, val); !r) {
                err1 = r;
                return;
            }
        }
    }};
    std::thread t2{[&] {
        for (const auto& [id, val] : std::initializer_list<std::pair<ConfigKeyId, SettingValue>>{
                 {ConfigKeyId::font_family, SettingValue::from_string("Inter")},
                 {ConfigKeyId::pointer_double_click_distance, SettingValue::from_int(8)},
                 {ConfigKeyId::window_background_opacity, SettingValue::from_float(0.8)},
                 {ConfigKeyId::open_programs, SettingValue::from_bool(false)},
                 {ConfigKeyId::render_software, SettingValue::from_bool(true)},
             }) {
            if (auto r = set_setting(shared, id, val); !r) {
                err2 = r;
                return;
            }
        }
    }};
    t1.join();
    t2.join();
    CHECK(err1.has_value());
    CHECK(err2.has_value());
    const SettingsOverlayResult merged = load_settings_overlay(shared);
    CHECK(merged.from_file);
    CHECK(merged.problems.empty());
    CHECK(merged.overlay.size() == 10);

    // Holding flock on the lock file delays set_setting until released.
    const fs::path lock_file = dir.path / ".concurrent.toml.lock";
    const int lock_fd = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    REQUIRE(lock_fd >= 0);
    REQUIRE(::flock(lock_fd, LOCK_EX) == 0);
    const auto start = std::chrono::steady_clock::now();
    std::thread releaser{[lock_fd] {
        std::this_thread::sleep_for(std::chrono::milliseconds{60});
        ::close(lock_fd);
    }};
    REQUIRE(set_setting(shared, ConfigKeyId::view_per_folder, SettingValue::from_bool(true)));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    releaser.join();
    CHECK(elapsed >= std::chrono::milliseconds{50});
    CHECK(load_settings_overlay(shared).overlay.contains(ConfigKeyId::view_per_folder));

    // (R2 #2) reset_settings and unset_setting acquire the lock BEFORE checking whether the file
    // exists, so a concurrent creator holding the lock finishes first and is then seen/removed.
    const fs::path race_file = dir.path / "race.toml";
    const fs::path race_lock = dir.path / ".race.toml.lock";
    REQUIRE_FALSE(fs::exists(race_file));
    {
        const int fd = ::open(race_lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        REQUIRE(fd >= 0);
        REQUIRE(::flock(fd, LOCK_EX) == 0);
        const auto t0 = std::chrono::steady_clock::now();
        std::thread creator{[fd, &dir] {
            std::this_thread::sleep_for(std::chrono::milliseconds{60});
            dir.write("race.toml", "[sidebar]\ntree = true\n");
            ::close(fd);
        }};
        REQUIRE(reset_settings(race_file));
        const auto dt = std::chrono::steady_clock::now() - t0;
        creator.join();
        CHECK(dt >= std::chrono::milliseconds{50});
        CHECK_FALSE(fs::exists(race_file));
    }
    {
        const int fd = ::open(race_lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        REQUIRE(fd >= 0);
        REQUIRE(::flock(fd, LOCK_EX) == 0);
        const auto t0 = std::chrono::steady_clock::now();
        std::thread creator{[fd, &dir] {
            std::this_thread::sleep_for(std::chrono::milliseconds{60});
            dir.write("race.toml", "[sidebar]\ntree = true\n");
            ::close(fd);
        }};
        REQUIRE(unset_setting(race_file, ConfigKeyId::sidebar_tree));
        const auto dt = std::chrono::steady_clock::now() - t0;
        creator.join();
        CHECK(dt >= std::chrono::milliseconds{50});
        CHECK_FALSE(fs::exists(race_file));
    }
}

TEST_CASE("settings overlay: TextFileStatus, FIFO/unreadable config, syntax origin tracking") {
    namespace fs = std::filesystem;
    const TempDir dir;

    // (8) TextFileStatus codes.
    CHECK(read_text_file(dir.path / "missing.toml").status == TextFileStatus::missing);
    const fs::path ok_file = dir.write("ok.toml", "hello");
    CHECK(read_text_file(ok_file).status == TextFileStatus::ok);
    CHECK(read_text_file(ok_file, 2).status == TextFileStatus::too_large);
    CHECK(read_text_file(dir.path).status == TextFileStatus::not_regular);

    // FIFO config.toml: problem reported, settings.toml beside it skipped.
    const TempDir fifo_dir;
    const fs::path fifo_cfg = fifo_dir.path / "config.toml";
    REQUIRE(::mkfifo(fifo_cfg.c_str(), 0600) == 0);
    fifo_dir.write("settings.toml", "[sidebar]\ntree = true\n");
    const ConfigResult fifo_res = load_config(fifo_cfg);
    CHECK(fifo_res.config_present);
    CHECK_FALSE(fifo_res.from_file);
    CHECK_FALSE(fifo_res.overlay_present);
    CHECK_FALSE(fifo_res.from_overlay);
    REQUIRE(fifo_res.problems.size() == 1);
    CHECK_FALSE(fifo_res.config.sidebar.tree);

    // Unreadable config.toml (0000): treated identically to FIFO (problem reported, overlay
    // skipped).
    if (::geteuid() != 0) {
        const TempDir perm_dir;
        const fs::path perm_cfg = perm_dir.write("config.toml", "[font]\nsize = 16\n");
        perm_dir.write("settings.toml", "[sidebar]\ntree = true\n");
        fs::permissions(perm_cfg, fs::perms::none);
        CHECK(read_text_file(perm_cfg).status == TextFileStatus::open_error);

        const ConfigResult perm_res = load_config(perm_cfg);
        CHECK(perm_res.config_present);
        CHECK_FALSE(perm_res.from_file);
        CHECK_FALSE(perm_res.overlay_present);
        CHECK_FALSE(perm_res.from_overlay);
        REQUIRE(perm_res.problems.size() == 1);
        CHECK_FALSE(perm_res.config.sidebar.tree);

        fs::permissions(perm_cfg, fs::perms::owner_read | fs::perms::owner_write);
    }

    // (6) Syntax origin tracking distinguishes config.toml vs settings.toml colours.
    const TempDir syn_dir;
    const fs::path syn_cfg = syn_dir.write("config.toml", R"(
[syntax]
keyword = "#111111"
comment = "#222222"
)");
    syn_dir.write("settings.toml", R"(
[syntax]
comment = "#333333"
string = "not-a-color"
background = "#282c34"
)");
    const ConfigResult syn_res = load_config(syn_cfg);
    CHECK_FALSE(syn_res.syntax_colour_from_overlay.at(0));  // keyword: from config.toml
    CHECK(syn_res.syntax_colour_from_overlay.at(4));        // comment: from settings.toml
    CHECK_FALSE(syn_res.syntax_colour_from_overlay.at(2));  // string: invalid in overlay
    CHECK(syn_res.syntax_background_from_overlay);          // background: from settings.toml
}

TEST_CASE("config: [network] disconnect_on_quit defaults true and overrides live") {
    const Config defaults;
    CHECK(defaults.network.disconnect_on_quit);

    const ConfigResult parsed =
        parse_config("[network]\ndisconnect_on_quit = false\n", "config.toml");
    CHECK(parsed.problems.empty());
    CHECK_FALSE(parsed.config.network.disconnect_on_quit);

    SettingsOverlay overlay;
    REQUIRE(overlay.set(ConfigKeyId::network_disconnect_on_quit, SettingValue::from_bool(false)));
    Config applied;
    apply_settings_overlay(overlay, applied);
    CHECK_FALSE(applied.network.disconnect_on_quit);

    SettingValue current;
    REQUIRE(current_setting(applied, ConfigKeyId::network_disconnect_on_quit, current));
    CHECK(current == SettingValue::from_bool(false));
}

TEST_CASE("config: [notifications] long_operations defaults true and overrides live") {
    const Config defaults;
    CHECK(defaults.notifications.long_operations);

    const ConfigResult parsed =
        parse_config("[notifications]\nlong_operations = false\n", "config.toml");
    CHECK(parsed.problems.empty());
    CHECK_FALSE(parsed.config.notifications.long_operations);

    SettingsOverlay overlay;
    REQUIRE(
        overlay.set(ConfigKeyId::notifications_long_operations, SettingValue::from_bool(false)));
    Config applied;
    apply_settings_overlay(overlay, applied);
    CHECK_FALSE(applied.notifications.long_operations);

    SettingValue current;
    REQUIRE(current_setting(applied, ConfigKeyId::notifications_long_operations, current));
    CHECK(current == SettingValue::from_bool(false));
}
