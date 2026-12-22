#include "nordend/views/settings_panel.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/config.hpp"
#include "nordend/core/config_keys.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/shortcuts.hpp"
#include "nordend/views/status_bar.hpp"
#include "temp_dir.hpp"

using nordend::core::Config;
using nordend::core::ConfigKeyId;
using nordend::core::ConfigKeyType;
using nordend::core::EventLoop;
using nordend::core::SettingsSnapshot;
using nordend::core::SettingValue;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::SettingsPanel;
using Part = nordend::views::SettingsPanel::Part;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}, std::string text = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.text = std::move(text);
    return event;
}

KeyEvent typed(char c) { return key(static_cast<xkb_keysym_t>(c), {}, std::string(1, c)); }

constexpr Modifiers kCtrl{.ctrl = true};

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

struct Write {
    ConfigKeyId id;
    bool set;  // false: unset
    SettingValue value;
};

// A panel over a snapshot held here, recording what it writes.
struct Panel {
    EventLoop loop;
    SettingsSnapshot snapshot;
    std::vector<Write> writes;
    int resets = 0;
    std::vector<fs::path> opened;
    int loads = 0;
    SettingsPanel panel{loop, [] {}};

    Panel() {
        panel.set_hooks({
            .config_file = "/config/config.toml",
            .settings_file = "/config/settings.toml",
            .load =
                [this] {
                    ++loads;
                    return snapshot;
                },
            .set = [this](ConfigKeyId id,
                          SettingValue value) { writes.push_back({id, true, std::move(value)}); },
            .unset = [this](ConfigKeyId id) { writes.push_back({id, false, {}}); },
            .reset_all = [this] { ++resets; },
            .open_file = [this](const fs::path& file) { opened.push_back(file); },
        });
    }

    void press(const KeyEvent& event) { panel.key(event); }

    void type(std::string_view text) {
        for (const char c : text) {
            press(typed(c));
        }
    }

    // Filters down to id's row, which is then the selected one.
    void pick(ConfigKeyId id) {
        press(key(XKB_KEY_a, kCtrl));  // the filter cleared, if any
        press(key(XKB_KEY_BackSpace));
        REQUIRE(panel.is_open());
        const std::vector<ConfigKeyId> shown = panel.shown();
        const auto at = std::ranges::find(shown, id);
        REQUIRE(at != shown.end());
        press(key(XKB_KEY_Down));  // on the rows, where Home picks the first
        press(key(XKB_KEY_Home));
        for (auto i = shown.begin(); i != at; ++i) {
            press(key(XKB_KEY_Down));
        }
        REQUIRE(panel.selected() == static_cast<std::size_t>(at - shown.begin()));
    }
};

std::size_t scalar_keys() {
    return static_cast<std::size_t>(
        std::ranges::count_if(nordend::core::kConfigKeys,
                              [](const nordend::core::ConfigKey& key) { return key.scalar; }));
}

}  // namespace

TEST_CASE("settings: current_setting reads back every scalar key apply_settings_overlay sets") {
    const Config defaults;
    for (const nordend::core::ConfigKey& key : nordend::core::kConfigKeys) {
        CAPTURE(key.name);
        SettingValue value;
        const bool has = nordend::core::current_setting(defaults, key.id, value);
        CHECK(has == (key.scalar && !key.optional));
        if (!key.scalar) {
            continue;
        }
        SettingValue chosen;
        switch (key.type) {
            case ConfigKeyType::boolean:
                chosen = SettingValue::from_bool(!key.default_bool);
                break;
            case ConfigKeyType::integer:
                chosen = SettingValue::from_int(key.int_max);
                break;
            case ConfigKeyType::floating:
                chosen = SettingValue::from_float(key.float_max);
                break;
            case ConfigKeyType::enumeration:
                chosen = SettingValue::from_enum(std::string{key.enum_value(1)});
                break;
            case ConfigKeyType::string:
                chosen = SettingValue::from_string("Chosen");
                break;
            case ConfigKeyType::color:
                chosen = SettingValue::from_color(0x123456);
                break;
            case ConfigKeyType::string_array:
            case ConfigKeyType::table_array:
                FAIL("a scalar key of an array type");
                break;
        }
        nordend::core::SettingsOverlay overlay;
        REQUIRE(overlay.set(key.id, chosen));
        Config config;
        nordend::core::apply_settings_overlay(overlay, config);
        REQUIRE(nordend::core::current_setting(config, key.id, value));
        CHECK(value == chosen);
    }
}

TEST_CASE("settings: a snapshot has config.toml alone and settings.toml over it") {
    TempDir dir;
    const fs::path config = dir.path / "config.toml";
    std::ofstream{config} << "[font]\nsize = 15.0\n[window]\ncorner_radius = 6\n";
    std::ofstream{dir.path / "settings.toml"} << "[window]\ncorner_radius = 2\n";
    SettingsSnapshot snapshot = nordend::core::load_settings_snapshot(config);
    CHECK(snapshot.base.font.size == doctest::Approx(15.0));
    CHECK(snapshot.base.window.corner_radius == 6);
    REQUIRE(snapshot.overlay.find(ConfigKeyId::window_corner_radius) != nullptr);
    CHECK(snapshot.overlay.find(ConfigKeyId::window_corner_radius)->int_value == 2);
    CHECK(snapshot.problem.empty());

    std::ofstream{dir.path / "settings.toml"} << "[window\n";
    snapshot = nordend::core::load_settings_snapshot(config);
    CHECK_FALSE(snapshot.problem.empty());
    CHECK_FALSE(snapshot.problem_in_config);

    // config.toml that does not parse keeps the settings in use: its problem comes first.
    std::ofstream{config} << "[font\n";
    snapshot = nordend::core::load_settings_snapshot(config);
    CHECK(snapshot.problem.starts_with(config.string()));
    CHECK(snapshot.problem_in_config);
    CHECK(snapshot.base.font.size == doctest::Approx(static_cast<double>(Config{}.font.size)));
    fs::remove(config);
    snapshot = nordend::core::load_settings_snapshot(config);
    CHECK(snapshot.base.font.size == doctest::Approx(static_cast<double>(Config{}.font.size)));
}

TEST_CASE("settings: settings.toml that is config.toml itself is noticed") {
    TempDir dir;
    const fs::path config = dir.path / "config.toml";
    CHECK_FALSE(nordend::core::settings_overlay_is_config(config));
    std::ofstream{config} << "[font]\nsize = 15.0\n";
    CHECK_FALSE(nordend::core::settings_overlay_is_config(config));
    CHECK(nordend::core::settings_overlay_is_config(dir.path / "settings.toml"));
    fs::create_symlink(config, dir.path / "settings.toml");
    CHECK(nordend::core::settings_overlay_is_config(config));
}

TEST_CASE("settings panel: holds nothing closed, every scalar key open") {
    Panel p;
    CHECK(p.panel.available());
    CHECK(p.panel.shown().empty());
    p.panel.open();
    REQUIRE(p.panel.is_open());
    CHECK(p.loads == 1);
    CHECK(p.panel.shown().size() == scalar_keys());
    p.panel.refresh();
    CHECK(p.loads == 2);
    p.panel.close();
    CHECK_FALSE(p.panel.is_open());
    CHECK(p.panel.shown().empty());
    p.panel.refresh();  // closed: nothing read
    CHECK(p.loads == 2);

    SettingsPanel without{p.loop, [] {}};
    CHECK_FALSE(without.available());
    without.open();
    CHECK_FALSE(without.is_open());
}

TEST_CASE("settings panel: typing filters by label, hint or key; Escape clears, then closes") {
    Panel p;
    p.panel.open();
    p.type("corner");
    CHECK(p.panel.shown() == std::vector{ConfigKeyId::window_corner_radius});
    p.press(key(XKB_KEY_a, kCtrl));
    p.type("SYNTAX.");
    CHECK(p.panel.shown().size() == 9);
    p.press(key(XKB_KEY_a, kCtrl));
    p.type("separately");  // a word of the hint
    CHECK(p.panel.shown() == std::vector{ConfigKeyId::view_per_folder});
    p.press(key(XKB_KEY_a, kCtrl));
    p.type("zzz");
    CHECK(p.panel.shown().empty());
    p.press(key(XKB_KEY_Return));  // no row: nothing
    p.press(key(XKB_KEY_Escape));
    CHECK(p.panel.filter().empty());
    CHECK(p.panel.shown().size() == scalar_keys());
    CHECK(p.panel.is_open());
    p.press(key(XKB_KEY_Escape));
    CHECK_FALSE(p.panel.is_open());
}

TEST_CASE("settings panel: Space is typed, until the arrows pick a row") {
    Panel p;
    p.panel.open();
    p.type("corner ");
    CHECK(p.panel.filter() == "corner ");
    p.type("radius");
    CHECK(p.panel.shown() == std::vector{ConfigKeyId::window_corner_radius});
    CHECK(p.writes.empty());
    CHECK_FALSE(p.panel.on_rows());

    p.press(key(XKB_KEY_a, kCtrl));
    p.type("per folder");
    REQUIRE(p.panel.shown() == std::vector{ConfigKeyId::view_per_folder});
    p.press(key(XKB_KEY_Down));
    CHECK(p.panel.on_rows());
    p.press(typed(' '));  // on the row: toggled
    REQUIRE(p.writes.size() == 1);
    CHECK(p.panel.filter() == "per folder");
    p.press(key(XKB_KEY_space, Modifiers{.shift = true}, " "));  // always a space
    CHECK(p.panel.filter() == "per folder ");
    CHECK_FALSE(p.panel.on_rows());
    p.press(key(XKB_KEY_Down));
    p.press(typed('x'));  // back to the filter
    CHECK_FALSE(p.panel.on_rows());
    p.press(typed(' '));
    CHECK(p.panel.filter() == "per folder x ");
    CHECK(p.writes.size() == 1);

    // Escape empties the search and goes back to it; no row, no toggle.
    p.press(key(XKB_KEY_Down));
    p.press(key(XKB_KEY_Escape));
    CHECK_FALSE(p.panel.on_rows());
    p.press(typed(' '));
    CHECK(p.panel.filter() == " ");
    p.type("zzz");
    REQUIRE(p.panel.shown().empty());
    p.press(key(XKB_KEY_Down));
    p.press(typed(' '));
    CHECK(p.panel.filter() == " zzz ");
    CHECK(p.writes.size() == 1);

    // A key that changes nothing keeps the row picked.
    p.press(key(XKB_KEY_Escape));
    for (int i = 0; i < 5; ++i) {
        p.press(key(XKB_KEY_Down));
    }
    p.press(key(XKB_KEY_BackSpace));  // nothing to take off
    CHECK(p.panel.selected() == 5);
    CHECK(p.panel.on_rows());
}

TEST_CASE("settings panel: typing, Left, Right, Home, End and Delete stay in the search") {
    Panel p;
    p.snapshot.overlay = {};
    REQUIRE(p.snapshot.overlay.set(ConfigKeyId::window_background_opacity,
                                   SettingValue::from_float(0.9)));
    p.panel.open();
    p.press(key(XKB_KEY_Delete));  // an empty search: nothing to delete, nothing unset
    p.type("opacit");
    REQUIRE(p.panel.shown() == std::vector{ConfigKeyId::window_background_opacity});
    p.press(key(XKB_KEY_Left));
    p.press(key(XKB_KEY_Left));
    p.press(key(XKB_KEY_Delete));
    CHECK(p.panel.filter() == "opact");
    p.press(key(XKB_KEY_Home));
    p.press(key(XKB_KEY_Right));
    CHECK(p.panel.field().selection().first == 1);
    p.press(key(XKB_KEY_End));
    CHECK(p.panel.field().selection().first == 5);
    p.panel.close();
    CHECK(p.writes.empty());
    CHECK_FALSE(p.panel.on_rows());

    p.panel.open();
    p.press(key(XKB_KEY_Down));
    p.press(key(XKB_KEY_Home));
    REQUIRE(p.panel.on_rows());
    CHECK(p.panel.selected() == 0);
}

TEST_CASE("settings panel: Space toggles, arrows set, Delete gives the key back") {
    Panel p;
    p.panel.open();
    p.pick(ConfigKeyId::view_per_folder);
    p.press(key(XKB_KEY_space));
    REQUIRE(p.writes.size() == 1);
    CHECK(p.writes.back().id == ConfigKeyId::view_per_folder);
    CHECK(p.writes.back().value == SettingValue::from_bool(true));
    CHECK(p.panel.overridden(ConfigKeyId::view_per_folder));
    p.press(key(XKB_KEY_Right));  // on already
    CHECK(p.writes.size() == 1);
    p.press(key(XKB_KEY_Left));
    REQUIRE(p.writes.size() == 2);
    CHECK(p.writes.back().value == SettingValue::from_bool(false));
    p.press(key(XKB_KEY_Delete));
    REQUIRE(p.writes.size() == 3);
    CHECK_FALSE(p.writes.back().set);
    CHECK_FALSE(p.panel.overridden(ConfigKeyId::view_per_folder));
    p.press(key(XKB_KEY_Delete));  // nothing set any more
    CHECK(p.writes.size() == 3);

    p.pick(ConfigKeyId::window_title_bar);
    p.press(key(XKB_KEY_Return));
    REQUIRE(p.writes.size() == 4);
    CHECK(p.writes.back().value == SettingValue::from_enum("compositor"));
    p.press(key(XKB_KEY_Right));  // the last value already
    CHECK(p.writes.size() == 4);
    p.press(key(XKB_KEY_Left));
    CHECK(p.writes.back().value == SettingValue::from_enum("integrated"));
}

TEST_CASE("settings panel: steps wait until they stop, within the key's bounds") {
    Panel p;
    p.snapshot.base.window.corner_radius = 24;
    p.panel.open();
    p.pick(ConfigKeyId::font_size);
    p.press(key(XKB_KEY_Right));
    p.press(key(XKB_KEY_Right));
    CHECK(p.writes.empty());
    SettingValue value;
    REQUIRE(p.panel.value_of(ConfigKeyId::font_size, value));
    CHECK(value.float_value == doctest::Approx(14.0));
    CHECK(p.panel.overridden(ConfigKeyId::font_size));
    p.panel.refresh();  // a reload meanwhile keeps them
    REQUIRE(p.panel.value_of(ConfigKeyId::font_size, value));
    CHECK(value.float_value == doctest::Approx(14.0));
    REQUIRE(run_until(p.loop, [&p] { return !p.writes.empty(); }));
    REQUIRE(p.writes.size() == 1);
    CHECK(p.writes.back().value == SettingValue::from_float(14.0));

    p.pick(ConfigKeyId::window_background_opacity);
    p.press(key(XKB_KEY_Right));  // 1 is the most
    p.press(key(XKB_KEY_Left));
    p.panel.close();  // what waits is written
    REQUIRE(p.writes.size() == 2);
    CHECK(p.writes.back().value.float_value == 0.95);

    p.panel.open();
    p.pick(ConfigKeyId::window_corner_radius);
    p.press(key(XKB_KEY_Right));
    p.panel.close();
    CHECK(p.writes.size() == 2);
}

TEST_CASE("settings panel: text and colours are edited in place") {
    Panel p;
    p.panel.open();
    p.pick(ConfigKeyId::terminal_program);
    SettingValue value;
    CHECK_FALSE(p.panel.value_of(ConfigKeyId::terminal_program, value));  // automatic
    p.press(key(XKB_KEY_Return));
    REQUIRE(p.panel.editing());
    p.type("foot");
    p.press(key(XKB_KEY_Return));
    CHECK_FALSE(p.panel.editing());
    REQUIRE(p.writes.size() == 1);
    CHECK(p.writes.back().value == SettingValue::from_string("foot"));
    p.press(key(XKB_KEY_space));
    REQUIRE(p.panel.editing());
    CHECK(p.panel.field().selected_text() == "foot");
    p.press(key(XKB_KEY_BackSpace));
    p.press(key(XKB_KEY_Return));
    REQUIRE(p.writes.size() == 2);
    CHECK_FALSE(p.writes.back().set);  // empty: automatic again

    p.pick(ConfigKeyId::syntax_keyword);
    p.press(key(XKB_KEY_Return));
    p.type("zz");
    p.press(key(XKB_KEY_Return));
    CHECK(p.panel.editing());
    CHECK_FALSE(p.panel.edit_error().empty());
    CHECK(p.writes.size() == 2);
    p.press(key(XKB_KEY_a, kCtrl));
    p.type("11aAff");
    CHECK(p.panel.edit_error().empty());
    p.press(key(XKB_KEY_Return));
    REQUIRE(p.writes.size() == 3);
    CHECK(p.writes.back().value == SettingValue::from_color(0x11aaff));

    p.press(key(XKB_KEY_Return));
    p.type("#000000");
    p.press(key(XKB_KEY_Escape));  // cancelled
    CHECK_FALSE(p.panel.editing());
    CHECK(p.panel.is_open());
    CHECK(p.writes.size() == 3);
    p.press(key(XKB_KEY_Return));
    p.panel.paste("#010203\nmore");
    p.panel.close();  // an edit is kept on the way out
    REQUIRE(p.writes.size() == 4);
    CHECK(p.writes.back().value == SettingValue::from_color(0x010203));
}

TEST_CASE("settings panel: settings.toml with a problem is only shown") {
    Panel p;
    p.snapshot.problem = "settings.toml:1:2: expected a value";
    p.snapshot.overlay = {};
    REQUIRE(p.snapshot.overlay.set(ConfigKeyId::sidebar_tree, SettingValue::from_bool(true)));
    p.panel.open();
    CHECK(p.panel.read_only());
    p.pick(ConfigKeyId::sidebar_tree);
    p.press(key(XKB_KEY_space));
    p.press(key(XKB_KEY_Delete));
    p.pick(ConfigKeyId::font_size);
    p.press(key(XKB_KEY_Right));
    p.pick(ConfigKeyId::terminal_program);
    p.press(key(XKB_KEY_Return));
    CHECK_FALSE(p.panel.editing());
    p.panel.close();
    CHECK(p.writes.empty());

    p.snapshot.problem.clear();
    p.panel.open();
    CHECK_FALSE(p.panel.read_only());
    p.panel.clear_overrides();
    CHECK_FALSE(p.panel.overridden(ConfigKeyId::sidebar_tree));
}

TEST_CASE("settings panel: drawn, its controls answer the pointer") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 800;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    Panel p;
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        p.panel.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                     SettingsPanel::Clock::now());
        renderer.end_frame();
    };
    using Kind = nordend::ui::PointerEvent::Kind;
    const auto click = [&](const nordend::ui::Rect& rect) {
        REQUIRE_FALSE(rect.empty());
        const float x = rect.x + (rect.width / 2.0F);
        const float y = rect.y + (rect.height / 2.0F);
        nordend::ui::PointerEvent event{.kind = Kind::press,
                                        .x = x,
                                        .y = y,
                                        .button = nordend::ui::PointerButton::left,
                                        .click_count = 1,
                                        .modifiers = {}};
        const bool taken = p.panel.pointer(event, SettingsPanel::Clock::now());
        event.kind = Kind::release;
        p.panel.pointer(event, SettingsPanel::Clock::now());
        draw();
        return taken;
    };
    p.panel.open();
    draw();
    CHECK(p.panel.card().width == doctest::Approx(820.0));
    CHECK(click(p.panel.part_rect(ConfigKeyId::window_activate_existing, Part::toggle)));
    REQUIRE(p.writes.size() == 1);
    CHECK(p.writes.back().value == SettingValue::from_bool(true));
    click(p.panel.part_rect(ConfigKeyId::window_activate_existing, Part::reset));
    REQUIRE(p.writes.size() == 2);
    CHECK_FALSE(p.writes.back().set);
    CHECK(p.panel.part_rect(ConfigKeyId::window_activate_existing, Part::reset).empty());
    click(p.panel.part_rect(ConfigKeyId::pointer_double_click_ms, Part::minus));
    click(p.panel.part_rect(ConfigKeyId::window_title_bar, Part::segment, 1));
    REQUIRE(p.writes.size() == 3);
    CHECK(p.writes.back().value == SettingValue::from_enum("compositor"));
    click(p.panel.part_rect(ConfigKeyId::font_family, Part::field));
    CHECK(p.panel.editing());
    click(p.panel.filter_rect());  // the edit is kept
    CHECK_FALSE(p.panel.editing());
    CHECK(p.writes.size() == 3);  // unchanged text: nothing written
    click(p.panel.open_button());
    CHECK(p.opened == std::vector<fs::path>{"/config/config.toml"});
    click(p.panel.reset_button());
    CHECK(p.resets == 1);
    // The wheel scrolls; a press outside the card is not the panel's.
    p.panel.pointer({.kind = Kind::scroll, .x = 500.0F, .y = 400.0F, .wheel_y = 20.0F},
                    SettingsPanel::Clock::now());
    draw();
    CHECK_FALSE(p.panel.pointer({.kind = Kind::press,
                                 .x = 2.0F,
                                 .y = 2.0F,
                                 .button = nordend::ui::PointerButton::left,
                                 .click_count = 1,
                                 .modifiers = {}},
                                SettingsPanel::Clock::now()));
    p.panel.close();
    REQUIRE(p.writes.size() == 4);  // the step of the double click, written on the way out
    CHECK(p.writes.back().value == SettingValue::from_int(350));

    // While settings.toml has a problem, the button opens it instead.
    p.snapshot.problem = "broken";
    p.panel.open();
    draw();
    click(p.panel.open_button());
    CHECK(p.opened.back() == "/config/settings.toml");
    click(p.panel.part_rect(ConfigKeyId::window_activate_existing, Part::toggle));
    CHECK(p.writes.size() == 4);
    p.panel.close();

    // While config.toml has one, the button opens config.toml.
    p.snapshot.problem_in_config = true;
    p.panel.open();
    CHECK(p.panel.read_only());
    draw();
    click(p.panel.open_button());
    CHECK(p.opened.back() == "/config/config.toml");
    click(p.panel.part_rect(ConfigKeyId::window_activate_existing, Part::toggle));
    CHECK(p.writes.size() == 4);
}

TEST_CASE("settings panel in the browser: Ctrl+, the palette and the status bar open it") {
    TempDir dir;
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&browser] { return !browser.loading(); }));
    const auto press = [&](const KeyEvent& event) {
        return browser.key(event, Browser::Clock::now());
    };
    const auto offered = [&] {
        return std::ranges::any_of(browser.palette_items(), [](const auto& item) {
            return item.id == "command:show_settings";
        });
    };

    // Without its files nothing opens it.
    CHECK(press(key(XKB_KEY_comma, kCtrl)));
    CHECK_FALSE(browser.settings_panel().is_open());
    CHECK_FALSE(offered());

    std::vector<Write> writes;
    browser.set_settings({
        .config_file = dir.path / "config.toml",
        .settings_file = dir.path / "settings.toml",
        .load = [] { return SettingsSnapshot{}; },
        .set = [&writes](ConfigKeyId id,
                         SettingValue value) { writes.push_back({id, true, std::move(value)}); },
        .unset = [&writes](ConfigKeyId id) { writes.push_back({id, false, {}}); },
        .reset_all = [&writes] { writes.push_back({ConfigKeyId::count, false, {}}); },
        .open_file = {},
    });
    CHECK(offered());
    CHECK(press(key(XKB_KEY_comma, kCtrl)));
    REQUIRE(browser.settings_panel().is_open());
    CHECK(press(key(XKB_KEY_2, kCtrl)));  // not the grid: the panel takes every key
    CHECK(browser.mode() == Browser::Mode::columns);
    CHECK(press(key(XKB_KEY_comma, kCtrl)));
    CHECK_FALSE(browser.settings_panel().is_open());
    // From the palette.
    browser.open_palette();
    browser.command_palette().set_query("settings");
    REQUIRE(browser.command_palette().highlighted());
    CHECK(press(key(XKB_KEY_Return)));
    REQUIRE(browser.settings_panel().is_open());
    CHECK_FALSE(browser.command_palette().is_open());
    CHECK(press(key(XKB_KEY_Escape)));
    CHECK_FALSE(browser.settings_panel().is_open());
    CHECK(writes.empty());
}

TEST_CASE("settings panel in the browser: the gear beside \"?\" opens it, Reset all asks first") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 800;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    TempDir dir;
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&browser] { return !browser.loading(); }));
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                     Browser::Clock::now());
        renderer.end_frame();
    };
    using Kind = nordend::ui::PointerEvent::Kind;
    const auto click = [&](const nordend::ui::Rect& rect) {
        REQUIRE_FALSE(rect.empty());
        nordend::ui::PointerEvent event{.kind = Kind::press,
                                        .x = rect.x + (rect.width / 2.0F),
                                        .y = rect.y + (rect.height / 2.0F),
                                        .button = nordend::ui::PointerButton::left,
                                        .click_count = 1,
                                        .modifiers = {}};
        browser.pointer(event, Browser::Clock::now());
        event.kind = Kind::release;
        browser.pointer(event, Browser::Clock::now());
        draw();
    };
    using nordend::views::StatusBar;
    draw();
    CHECK(browser.status_bar().button_bounds(StatusBar::kSettingsButton).empty());
    const nordend::ui::Rect help = browser.status_bar().button_bounds(StatusBar::kHelpButton);

    int resets = 0;
    browser.set_settings({
        .config_file = dir.path / "config.toml",
        .settings_file = dir.path / "settings.toml",
        .load = [] { return SettingsSnapshot{}; },
        .set = {},
        .unset = {},
        .reset_all = [&resets] { ++resets; },
        .open_file = {},
    });
    draw();
    const nordend::ui::Rect gear = browser.status_bar().button_bounds(StatusBar::kSettingsButton);
    REQUIRE_FALSE(gear.empty());
    CHECK(browser.status_bar().button_bounds(StatusBar::kHelpButton).x == help.x);
    CHECK(gear.right() < help.x);
    click(gear);
    REQUIRE(browser.settings_panel().is_open());
    click(browser.settings_panel().reset_button());
    CHECK(resets == 0);
    CHECK(browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));  // the question's Cancel
    CHECK(browser.settings_panel().is_open());
    click(browser.settings_panel().reset_button());
    CHECK(browser.key(key(XKB_KEY_Return), Browser::Clock::now()));  // Enter: Reset
    CHECK(resets == 1);
    click({1.0F, 1.0F, 2.0F, 2.0F});  // outside the card
    CHECK_FALSE(browser.settings_panel().is_open());
}
