#include "nordend/views/command_palette.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fnmatch.h>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "nordend/views/fuzzy.hpp"
#include "nordend/views/shortcuts.hpp"
#include "nordend/views/state.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::CursorShape;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Command;
using nordend::views::CommandPalette;
using nordend::views::fit_label;
using nordend::views::fuzzy_positions;
using nordend::views::fuzzy_score;
using nordend::views::FuzzyQuery;
using nordend::views::LabelRun;
using nordend::views::PaletteItem;
using nordend::views::State;
using nordend::views::SystemClipboard;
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

// The best match first: the labels of what the palette shows.
std::vector<std::string> labels(const CommandPalette& palette) {
    std::vector<std::string> out;
    for (const std::size_t index : palette.shown()) {
        out.push_back(palette.items()[index].label);
    }
    return out;
}

std::vector<PaletteItem> plain_items(const std::vector<std::string>& names) {
    std::vector<PaletteItem> items;
    items.reserve(names.size());
    for (const std::string& name : names) {
        items.push_back({.id = name,
                         .label = name,
                         .keys = {},
                         .remember = true,
                         .action = {},
                         .path = false,
                         .quick_look = {},
                         .open = {}});
    }
    return items;
}

}  // namespace

TEST_CASE("fuzzy: in order anywhere, any case, best placement first") {
    CHECK(fuzzy_score("", "anything") == 0.0);
    CHECK(fuzzy_score("ntab", "New Tab"));
    CHECK(fuzzy_score("NEW", "New Tab"));  // case does not matter
    CHECK_FALSE(fuzzy_score("xyz", "New Tab"));
    CHECK_FALSE(fuzzy_score("New Tab and more", "New Tab"));  // longer than the text
    // Word starts and runs win.
    const auto score = [](std::string_view query, std::string_view text) {
        const std::optional<double> found = fuzzy_score(query, text);
        REQUIRE(found);
        return found.value_or(0.0);
    };
    CHECK(score("nt", "New Tab") > score("nt", "Open in Terminal"));
    CHECK(score("tab", "New Tab") > score("tab", "Show the Details Table"));
    CHECK(fuzzy_positions("nt", "New Tab") == std::vector<std::size_t>{0, 4});
    CHECK(fuzzy_positions("xyz", "New Tab").empty());
    CHECK(fuzzy_positions("", "New Tab").empty());
    // UTF-8 case folding works across accented letters in fuzzy matching.
    CHECK(fuzzy_score("città", "Go to Città"));
    CHECK(fuzzy_score("łódź", "ŁÓDŹ.jpg"));
    CHECK(fuzzy_positions("tà", "Città").size() == 3);
    CHECK(fuzzy_positions("łódź", "ŁÓDŹ.jpg") == std::vector<std::size_t>{0, 1, 2, 3, 4, 5, 6});
    // Wildcards stay literal fuzzy characters in the command palette (not globs).
    CHECK_FALSE(fuzzy_score("*.txt", "notes.txt"));
    CHECK(fuzzy_score("*.txt", "Select *.txt"));
    CHECK(fuzzy_positions("*.txt", "Select *.txt") == std::vector<std::size_t>{7, 8, 9, 10, 11});
    CHECK_FALSE(fuzzy_score("n?w", "New Tab"));
    CHECK(fuzzy_score("[ab]*", "Filter [ab]* files"));
}

TEST_CASE("palette: filters as it is typed, the best first, recent first when empty") {
    CommandPalette palette{[] {}};
    palette.open(plain_items({"Open in Terminal", "New Folder", "New Tab", "Next Tab",
                              "Show Hidden Files", "Sort by Name"}),
                 {"Sort by Name", "gone", "New Tab"}, "Type a command");
    REQUIRE(palette.is_open());
    // Nothing typed: the recently used (those still offered), then the rest in order.
    CHECK(labels(palette) == std::vector<std::string>{"Sort by Name", "New Tab", "Open in Terminal",
                                                      "New Folder", "Next Tab",
                                                      "Show Hidden Files"});
    CHECK(palette.highlighted() == 0);

    palette.key(typed('n'));
    palette.key(typed('f'));
    CHECK(palette.query() == "nf");
    REQUIRE_FALSE(palette.shown().empty());
    CHECK(labels(palette).front() == "New Folder");

    palette.set_query("ntab");
    const std::vector<std::string> tabs = labels(palette);
    CHECK(tabs.front() == "New Tab");
    CHECK(std::ranges::find(tabs, "Next Tab") != tabs.end());

    palette.set_query("zzz");
    CHECK(palette.shown().empty());
    CHECK_FALSE(palette.highlighted());
    palette.key(key(XKB_KEY_Return));  // nothing to run
    CHECK(palette.is_open());

    palette.key(key(XKB_KEY_BackSpace));
    palette.key(key(XKB_KEY_BackSpace));
    palette.key(key(XKB_KEY_BackSpace));
    CHECK(palette.query().empty());
    CHECK(palette.shown().size() == 6);
}

TEST_CASE("palette: a label too long keeps its match in sight, lit (issue #25)") {
    // One unit a character ("…" too), whatever its bytes.
    const auto width = [](std::string_view text) {
        return static_cast<float>(std::ranges::count_if(
            text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
    };
    const auto text_of = [](const std::vector<LabelRun>& runs) {
        std::string text;
        for (const LabelRun& run : runs) {
            text += run.text;
        }
        return text;
    };
    const auto lit_of = [](const std::vector<LabelRun>& runs) {
        std::vector<std::string> lit;
        for (const LabelRun& run : runs) {
            if (run.lit) {
                lit.push_back(run.text);
            }
        }
        return lit;
    };

    // It fits: the whole label, its matches lit.
    const std::vector<std::size_t> nt{0, 4};
    CHECK(fit_label("New Tab", nt, false, 100.0F, width) ==
          std::vector<LabelRun>{{"N", true}, {"ew ", false}, {"T", true}, {"ab", false}});

    // A path: its name whole, as much of its start as fits.
    const std::string path = "Documents/Projects/2026/report.pdf";
    const std::vector<std::size_t> rep = FuzzyQuery{"rep"}.path_positions(path);
    const std::vector<LabelRun> cut = fit_label(path, rep, true, 20.0F, width);
    CHECK(text_of(cut) == "Document…/report.pdf");
    CHECK(lit_of(cut) == std::vector<std::string>{"rep"});

    // A name alone too long (stradus64's): from its match on, the match lit.
    const std::string name =
        "2026-11-16 @absolute_bajoding human slop existed long  before LLMs [UOqxEJwvhpY].webm";
    const std::vector<std::size_t> slo = FuzzyQuery{"slo"}.path_positions(name);
    REQUIRE_FALSE(slo.empty());
    const std::vector<LabelRun> shown = fit_label(name, slo, true, 30.0F, width);
    CHECK(width(text_of(shown)) <= 30.0F);
    CHECK(text_of(shown).starts_with("…"));
    CHECK(lit_of(shown) == std::vector<std::string>{"slo"});

    // Cuts fall between characters, never inside one.
    const std::vector<std::size_t> fifth{8};  // the fifth "à"
    const std::vector<LabelRun> accents = fit_label("àààààààààà", fifth, false, 5.0F, width);
    CHECK(text_of(accents) == "…ààà…");
    CHECK(lit_of(accents) == std::vector<std::string>{"à"});
    // Not one character fits: only "…".
    CHECK(text_of(fit_label("New Tab", nt, false, 1.5F, width)) == "…");
}

TEST_CASE("palette: commands take terms in any order; Space is always a space there") {
    CommandPalette palette{[] {}};
    palette.open(plain_items({"Open in Terminal", "Copy Path", "Paste", "New Tab"}), {},
                 "Type a command");
    for (const char c : std::string_view{"pa co"}) {
        palette.key(typed(c));
    }
    CHECK(palette.query() == "pa co");
    CHECK(labels(palette) == std::vector<std::string>{"Copy Path"});
    // No Quick Look among commands: from the list too, Space types.
    palette.key(key(XKB_KEY_Down));
    palette.key(typed(' '));
    CHECK(palette.is_open());
    CHECK(palette.query() == "pa co ");
}

TEST_CASE("palette: arrows move within the list, Enter runs and closes, Escape closes") {
    CommandPalette palette{[] {}};
    std::vector<std::string> ran;
    std::vector<std::string> chosen;
    palette.set_chosen_handler([&](const std::string& id) { chosen.push_back(id); });
    std::vector<PaletteItem> items = plain_items({"One", "Two", "Three"});
    for (PaletteItem& item : items) {
        item.action = [&ran, label = item.label] { ran.push_back(label); };
    }
    items[2].remember = false;
    palette.open(items, {}, "");
    palette.key(key(XKB_KEY_Up));  // already at the top
    CHECK(palette.highlighted() == 0);
    palette.key(key(XKB_KEY_Down));
    palette.key(key(XKB_KEY_Down));
    palette.key(key(XKB_KEY_Down));  // stays on the last
    CHECK(palette.highlighted() == 2);
    palette.key(key(XKB_KEY_Page_Up));
    CHECK(palette.highlighted() == 0);
    palette.key(key(XKB_KEY_Page_Down));
    CHECK(palette.highlighted() == 2);
    palette.key(key(XKB_KEY_Up));
    palette.key(key(XKB_KEY_Return));
    CHECK_FALSE(palette.is_open());
    CHECK(ran == std::vector<std::string>{"Two"});
    CHECK(chosen == std::vector<std::string>{"Two"});

    palette.open(items, {}, "");
    palette.key(key(XKB_KEY_End));  // the field's: the caret
    palette.key(key(XKB_KEY_Page_Down));
    palette.choose_highlighted();
    CHECK(ran == std::vector<std::string>{"Two", "Three"});
    CHECK(chosen == std::vector<std::string>{"Two"});  // Three is not remembered

    palette.open(items, {}, "");
    palette.key(key(XKB_KEY_Escape));
    CHECK_FALSE(palette.is_open());
    CHECK(ran.size() == 2);

    // A paste: its first line, without control characters.
    palette.open(items, {}, "");
    palette.paste("Th\tree\nsecond line");
    CHECK(palette.query() == "Three");
    CHECK(labels(palette).front() == "Three");
}

TEST_CASE("palette: the selection cut out of the query, the list filters again") {
    CommandPalette palette{[] {}};
    palette.open(plain_items({"One", "Two", "Three", "Four", "Five", "Six"}), {}, "");
    palette.set_query("zzz");
    CHECK(palette.shown().empty());
    CHECK(palette.cut().empty());  // nothing selected
    CHECK(palette.query() == "zzz");
    palette.key(key(XKB_KEY_a, kCtrl));
    CHECK(palette.field().selected_text() == "zzz");
    CHECK(palette.cut() == "zzz");
    CHECK(palette.query().empty());
    CHECK(palette.shown().size() == 6);
}

TEST_CASE("palette: filtering 500 items takes well under a millisecond a key") {
    std::vector<std::string> names;
    names.reserve(500);
    for (int i = 0; i < 500; ++i) {
        names.push_back(std::format("Go to Some Folder Number {} in the Photos", i));
    }
    CommandPalette palette{[] {}};
    palette.open(plain_items(names), {}, "");
    const std::string query = "photos";
    const auto start = std::chrono::steady_clock::now();
    for (const char c : query) {
        palette.key(typed(c));
    }
    const auto each = (std::chrono::steady_clock::now() - start) / query.size();
    const double ms = std::chrono::duration<double, std::milli>(each).count();
    MESSAGE(std::format("filtering 500 items: {:.3f} ms a key", ms));
    CHECK(palette.shown().size() == 500);
    CHECK(ms < 10.0);  // the target is 1 ms in a release build; sanitizers are slower
}

namespace {

// a/{one.txt, sub/}, b/, in the columns at a, with two places.
struct Fixture {
    TempDir dir;
    fs::path a = dir.path / "a";
    fs::path b = dir.path / "b";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](CursorShape /*shape*/) {}};

    Fixture() {
        fs::create_directories(a / "sub");
        fs::create_directories(b);
        std::ofstream{a / "one.txt"} << "1";
        browser.set_home_trash(dir.path / "Trash");
        browser.set_places({{.section = nordend::fs::Place::Section::places,
                             .label = "Bee",
                             .path = b,
                             .icon = "folder",
                             .disk = {}}});
        browser.open(a);
        REQUIRE(settle());
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    [[nodiscard]] std::set<std::string> ids() {
        std::set<std::string> out;
        for (const PaletteItem& item : browser.palette_items()) {
            out.insert(item.id);
        }
        return out;
    }

    // Opens the palette, types query, runs the best match.
    void run(std::string_view query) {
        REQUIRE(press(key(XKB_KEY_k, kCtrl)));
        REQUIRE(browser.command_palette().is_open());
        browser.command_palette().set_query(std::string{query});
        REQUIRE(browser.command_palette().highlighted());
        press(key(XKB_KEY_Return));
        CHECK_FALSE(browser.command_palette().is_open());
        REQUIRE(settle());
    }
};

}  // namespace

TEST_CASE("palette in the browser: Ctrl+K opens and closes it, and it takes every key") {
    Fixture f;
    CHECK(f.press(key(XKB_KEY_k, kCtrl)));
    REQUIRE(f.browser.command_palette().is_open());
    CHECK(f.press(key(XKB_KEY_2, kCtrl)));  // not the grid: the palette's
    CHECK(f.browser.mode() == Browser::Mode::columns);
    CHECK(f.press(typed('g')));
    CHECK(f.browser.command_palette().query() == "g");
    CHECK(f.press(key(XKB_KEY_K, kCtrl)));  // Ctrl+K again (Caps Lock on)
    CHECK_FALSE(f.browser.command_palette().is_open());
    // The context menu gives way to it.
    f.browser.open_menu(100, 100, false);
    REQUIRE(f.browser.context_menu().is_open());
    f.browser.open_palette();
    CHECK_FALSE(f.browser.context_menu().is_open());
    CHECK(f.browser.command_palette().is_open());
}

TEST_CASE("palette in the browser: Ctrl+C and Ctrl+X take the query's selection as text") {
    Fixture f;
    std::vector<SystemClipboard::Format> offered;
    SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<SystemClipboard::Format> formats) {
        offered = std::move(formats);
    };
    f.browser.set_system_clipboard(std::move(clipboard));
    CHECK(f.press(key(XKB_KEY_k, kCtrl)));
    for (const char c : std::string_view{"grid"}) {
        CHECK(f.press(typed(c)));
    }
    CHECK(f.press(key(XKB_KEY_a, kCtrl)));
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front() == SystemClipboard::Format{"text/plain;charset=utf-8", "grid"});
    CHECK(f.browser.command_palette().query() == "grid");
    offered.clear();
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front().second == "grid");
    CHECK(f.browser.command_palette().query().empty());
    CHECK(f.browser.command_palette().is_open());
}

TEST_CASE("palette in the browser: every command is offered where it can be used") {
    Fixture f;
    std::set<std::string> seen = f.ids();
    // A file under the cursor: what acts on it.
    f.press(key(XKB_KEY_Down));  // sub → one.txt (columns: a's entries)
    seen.merge(f.ids());
    // Two tabs, the grid, history behind.
    f.browser.new_tab();
    f.browser.set_mode(Browser::Mode::grid);
    f.browser.open(f.b);
    REQUIRE(f.settle());
    CHECK_FALSE(f.ids().contains("command:reopen_tab"));  // nothing closed yet
    seen.merge(f.ids());                                  // back
    f.browser.back();
    REQUIRE(f.settle());
    seen.merge(f.ids());
    // Something to paste, undo and redo.
    f.browser.open(f.a);
    REQUIRE(f.settle());
    f.press(key(XKB_KEY_Down));
    f.press(key(XKB_KEY_c, kCtrl));
    seen.merge(f.ids());
    f.browser.close_tab(0);
    seen.merge(f.ids());
    f.browser.toggle_split();
    REQUIRE(f.settle());
    seen.merge(f.ids());
    f.browser.close_split();

    // Every command of the shortcuts but those the palette has no use for (or offers only
    // while there is something to undo, redo or stop).
    const std::set<Command> not_in_palette{
        Command::none,          Command::context_menu,
        Command::select_tab,    Command::command_palette,
        Command::undo,          Command::redo,
        Command::stop_transfer, Command::refresh};  // in search results only
    const std::vector<std::pair<Command, const char*>> commands{
        {Command::columns_view, "columns_view"},
        {Command::grid_view, "grid_view"},
        {Command::details_view, "details_view"},
        {Command::toggle_info, "toggle_info"},
        {Command::toggle_sidebar, "toggle_sidebar"},
        {Command::focus_sidebar, "focus_sidebar"},
        {Command::toggle_split, "toggle_split"},
        {Command::switch_pane, "switch_pane"},
        {Command::quick_look, "quick_look"},
        {Command::show_shortcuts, "show_shortcuts"},
        {Command::rename, "rename"},
        {Command::batch_rename, "batch_rename"},
        {Command::new_folder, "new_folder"},
        {Command::new_file, "new_file"},
        {Command::copy, "copy"},
        {Command::copy_path, "copy_path"},
        {Command::cut, "cut"},
        {Command::paste, "paste"},
        {Command::trash, "trash"},
        {Command::erase, "erase"},
        {Command::back, "back"},
        {Command::forward, "forward"},
        {Command::path_entry, "path_entry"},
        {Command::toggle_hidden, "toggle_hidden"},
        {Command::add_bookmark, "add_bookmark"},
        {Command::new_tab, "new_tab"},
        {Command::close_tab, "close_tab"},
        {Command::reopen_tab, "reopen_tab"},
        {Command::next_tab, "next_tab"},
        {Command::previous_tab, "previous_tab"},
        {Command::find_files, "find_files"},
        {Command::select_pattern, "select_pattern"},
    };
    for (const nordend::views::Shortcut& shortcut : nordend::views::shortcuts()) {
        if (not_in_palette.contains(shortcut.command)) {
            continue;
        }
        const auto it =
            std::ranges::find(commands, shortcut.command, &std::pair<Command, const char*>::first);
        if (it == commands.end()) {
            // open_terminal and show_settings: only with their handlers (none in the tests).
            CHECK((shortcut.command == Command::open_terminal ||
                   shortcut.command == Command::show_settings));
            continue;
        }
        const std::string id = std::string{"command:"} + it->second;
        CAPTURE(id);
        CHECK(seen.contains(id));
    }
    for (const char* id : {
             "sort:size",
             "sort:descending",
             "view:zoom_in",
             "view:select_all",
             "view:invert_selection",
             "view:parent",
             "go:",
             "command:empty_trash",
             "command:open",
             "command:create_link",
             "command:swap_panes",
             "command:same_other_pane",
         }) {
        if (std::string_view{id} == "go:") {
            CHECK(seen.contains("go:" + f.b.string()));
        } else {
            CAPTURE(id);
            CHECK(seen.contains(id));
        }
    }
    // The other tab, by number; no Quit without a handler.
    CHECK(seen.contains("tab:0"));  // from the second tab, the first
    CHECK_FALSE(seen.contains("command:quit"));
    f.browser.open_palette();
    const auto& items = f.browser.command_palette().items();
    const auto new_file_item =
        std::ranges::find(items, "command:new_file", &nordend::views::PaletteItem::id);
    REQUIRE(new_file_item != items.end());
    CHECK(new_file_item->keys == "Ctrl+Alt+N");
    f.browser.command_palette().close();
    f.browser.set_quit_handler([] {});
    CHECK(f.ids().contains("command:quit"));
}

TEST_CASE("palette in the browser: an item does what its key does") {
    Fixture f;
    f.run("show grid");
    CHECK(f.browser.mode() == Browser::Mode::grid);
    f.run("hidden");
    CHECK(f.browser.shows_hidden());
    f.run("hidden");  // now "Hide Hidden Files"
    CHECK_FALSE(f.browser.shows_hidden());
    f.run("new tab");
    CHECK(f.browser.tab_count() == 2);
    CHECK(f.browser.active_tab() == 1);
    f.run("tab 1");
    CHECK(f.browser.active_tab() == 0);
    f.run("sort size");
    CHECK(f.browser.sort_order().key == nordend::fs::SortKey::size);
    f.run("go to bee");
    REQUIRE(f.browser.columns().column_count() > 0);
    CHECK(f.browser.state().palette_recent.front() == "go:" + f.b.string());

    // The keys' path: a view switch from the palette and from Ctrl+3 leave the same state.
    Fixture g;
    f.run("show details");
    g.press(key(XKB_KEY_3, kCtrl));
    CHECK(f.browser.mode() == g.browser.mode());
}

TEST_CASE("palette in the browser: Invert Selection does what Ctrl+Shift+I does") {
    Fixture f;
    Fixture g;
    f.run("invert");
    REQUIRE(g.press(key(XKB_KEY_I, {.ctrl = true, .shift = true})));
    const std::vector<std::string> inverted =
        f.browser.columns().focused_folder()->selected_names();
    CHECK_FALSE(inverted.empty());
    CHECK(inverted == g.browser.columns().focused_folder()->selected_names());
    CHECK(f.browser.state().palette_recent.front() == "view:invert_selection");
}

TEST_CASE("palette in the browser: the recently used come back first, and in state.toml") {
    Fixture f;
    f.run("show grid");
    f.run("new tab");
    f.run("hidden");
    const std::vector<std::string> recent = f.browser.palette_recent();
    REQUIRE(recent.size() == 3);
    CHECK(recent[0] == "command:toggle_hidden");
    CHECK(recent[1] == "command:new_tab");
    CHECK(recent[2] == "command:grid_view");

    f.browser.open_palette();
    // "Show Grid" is not offered in the grid; the other two come first, the latest first (the
    // hidden files' item under its other label).
    const auto& palette = f.browser.command_palette();
    REQUIRE(palette.shown().size() > 2);
    CHECK(palette.items()[palette.shown()[0]].id == "command:toggle_hidden");
    CHECK(palette.items()[palette.shown()[0]].label == "Hide Hidden Files");
    CHECK(palette.items()[palette.shown()[1]].id == "command:new_tab");
    f.browser.command_palette().close();

    // Through state.toml and back.
    const State state = f.browser.state();
    const nordend::views::StateResult read =
        nordend::views::parse_state(nordend::views::format_state(state), "state.toml");
    CHECK(read.problems.empty());
    CHECK(read.state.palette_recent == recent);
    Fixture g;
    g.browser.apply(read.state);
    CHECK(g.browser.palette_recent() == recent);
}

TEST_CASE("palette in the browser: in the field a drag selects, a double click selects all") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 700;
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
    Fixture f;
    CommandPalette& palette = f.browser.command_palette();
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    using Kind = nordend::ui::PointerEvent::Kind;
    const auto pointer = [&](Kind kind, float x, float y, int clicks = 1) {
        f.browser.pointer({.kind = kind,
                           .x = x,
                           .y = y,
                           .button = nordend::ui::PointerButton::left,
                           .click_count = clicks,
                           .modifiers = {}},
                          Browser::Clock::now());
    };
    CHECK(f.press(key(XKB_KEY_k, kCtrl)));
    palette.set_query("grid view");
    draw();
    const nordend::ui::Rect box = palette.field_bounds();
    REQUIRE_FALSE(box.empty());
    const float y = box.y + (box.height / 2.0F);

    // From the end of the query to past the panel's left edge: all of it, the palette still open.
    pointer(Kind::press, box.right() - 1.0F, y);
    pointer(Kind::motion, box.x - 50.0F, y);
    pointer(Kind::release, box.x - 50.0F, y);
    REQUIRE(palette.is_open());
    CHECK(f.press(typed('x')));
    CHECK(palette.query() == "x");

    palette.set_query("grid view");
    draw();
    pointer(Kind::press, box.x + (box.width / 2.0F), y);
    pointer(Kind::release, box.x + (box.width / 2.0F), y);
    pointer(Kind::press, box.x + (box.width / 2.0F), y, 2);
    pointer(Kind::release, box.x + (box.width / 2.0F), y, 2);
    CHECK(f.press(typed('y')));
    CHECK(palette.query() == "y");

    // A copy's question waits until the palette closes: the drag, its release and the letters stay
    // the palette's.
    palette.set_query("grid view");
    draw();
    pointer(Kind::press, box.right() - 1.0F, y);
    nordend::fs::Conflict conflict;
    conflict.name = "one.txt";
    conflict.destination = f.b;
    f.browser.conflict_dialog().open(conflict, "b", [](auto&&...) {});
    pointer(Kind::release, box.right() - 1.0F, y);
    pointer(Kind::motion, box.x - 50.0F, y);
    CHECK(f.press(typed('z')));
    CHECK(palette.query() == "grid viewz");
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(palette.is_open());
    REQUIRE(f.browser.conflict_dialog().is_open());
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.conflict_dialog().is_open());
}

TEST_CASE("state: palette.recent keeps strings only, ten at most") {
    std::string list;
    for (int i = 0; i < 12; ++i) {
        list += std::format("\"id{}\", ", i);
    }
    const nordend::views::StateResult read =
        nordend::views::parse_state("[palette]\nrecent = [" + list + "3, \"\"]\n", "s.toml");
    CHECK(read.state.palette_recent.size() == State::kMaxRecent);
    CHECK(read.state.palette_recent.front() == "id0");
    const nordend::views::StateResult wrong =
        nordend::views::parse_state("[palette]\nrecent = \"id\"\n", "s.toml");
    CHECK(wrong.state.palette_recent.empty());
    CHECK(wrong.problems.size() == 1);
}

namespace {

struct PatternFixture : Fixture {
    PatternFixture() {
        for (const char* name : {"P1.ORF", "P1.JPG", "p2.orf", "IMG 001.jpg", ".hidden.orf"}) {
            std::ofstream{a / name} << name;
        }
        REQUIRE(run_until(loop, [this] { return folder()->entries().size() == 6; }));
    }

    std::shared_ptr<nordend::views::Folder> folder() { return browser.columns().focused_folder(); }

    void type(std::string_view text) {
        for (const char c : text) {
            press(c == ' ' ? key(XKB_KEY_space, {}, " ") : typed(c));
        }
    }
};

}  // namespace

TEST_CASE("select by name: the glob typed, wildcards as typed, else anywhere in a name") {
    using nordend::views::name_glob;
    CHECK(name_glob("").empty());
    CHECK(name_glob("ORF") == "*ORF*");
    CHECK(name_glob("*.ORF") == "*.ORF");
    CHECK(name_glob("IMG_00??.*") == "IMG_00??.*");
    CHECK(name_glob("[ab]*") == "[ab]*");
}

TEST_CASE("select by name: matching ignores case and leaves hidden files out while hidden") {
    PatternFixture f;
    auto names = [&f](const std::vector<std::size_t>& rows) {
        std::set<std::string> out;
        for (const std::size_t r : rows) {
            out.insert(f.folder()->entries()[r].name);
        }
        return out;
    };
    CHECK(names(f.folder()->matching("*.orf")) == std::set<std::string>{"P1.ORF", "p2.orf"});
    CHECK(f.folder()->matching("").empty());
    CHECK(f.folder()->matching("*.xyz").empty());
    f.press(key(XKB_KEY_h, kCtrl));
    REQUIRE(f.settle());
    CHECK(names(f.folder()->matching("*.orf")) ==
          std::set<std::string>{"P1.ORF", "p2.orf", ".hidden.orf"});
}

TEST_CASE("select by name: UTF-8 case folding and ? over whole characters") {
    Fixture f;
    std::ofstream{f.a / "ŁÓDŹ.jpg"} << "a";
    std::ofstream{f.a / "kąt.jpg"} << "b";
    REQUIRE(run_until(
        f.loop, [&f] { return f.browser.columns().focused_folder()->entries().size() == 4; }));
    const auto folder = f.browser.columns().focused_folder();
    const auto names = [&folder](const std::vector<std::size_t>& rows) {
        std::set<std::string> out;
        for (const std::size_t r : rows) {
            out.insert(folder->entries()[r].name);
        }
        return out;
    };
    CHECK(names(folder->matching("*łódź*")) == std::set<std::string>{"ŁÓDŹ.jpg"});
    CHECK(names(folder->matching("k?t.jpg")) == std::set<std::string>{"kąt.jpg"});
}

TEST_CASE(
    "select by name: the rows become the selection or join it; the cursor moves only off them") {
    PatternFixture f;
    auto folder = f.folder();
    folder->select_name("one.txt");
    folder->select_rows(folder->matching("*.orf"), false);
    CHECK(folder->selected_names().size() == 2);
    CHECK_FALSE(folder->is_selected("one.txt"));
    REQUIRE(folder->cursor_entry() != nullptr);
    CHECK(fnmatch("*.orf", folder->cursor_entry()->name.c_str(), FNM_CASEFOLD) == 0);
    folder->select_name("p2.orf");
    folder->select_rows(folder->matching("*.orf"), false);
    CHECK(folder->cursor_entry()->name == "p2.orf");
    folder->select_name("sub");
    folder->select_rows(folder->matching("*.orf"), true);
    CHECK(folder->selected_count() == 3);
    CHECK(folder->is_selected("sub"));
    folder->select_rows({}, false);
    CHECK(folder->selected_count() == 3);
}

TEST_CASE(
    "palette in the browser: Ctrl+S selects by name, counts as it is typed, Escape leaves the "
    "selection") {
    PatternFixture f;
    REQUIRE(f.press(key(XKB_KEY_s, kCtrl)));
    auto& palette = f.browser.command_palette();
    REQUIRE(palette.is_open());
    CHECK(palette.external());
    f.type("*.orf");
    CHECK(palette.status() == "2 of 6 match");
    REQUIRE(palette.items().size() == 1);
    CHECK(palette.items().front().id == "pattern:select");
    f.press(key(XKB_KEY_Return));
    CHECK_FALSE(palette.is_open());
    CHECK(f.folder()->selected_names() == std::vector<std::string>{"P1.ORF", "p2.orf"});
    f.press(key(XKB_KEY_s, kCtrl));
    f.type("jpg");
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(palette.is_open());
    CHECK(f.folder()->selected_names() == std::vector<std::string>{"P1.ORF", "p2.orf"});
    f.press(key(XKB_KEY_s, kCtrl));
    f.press(key(XKB_KEY_S, kCtrl));
    CHECK_FALSE(palette.is_open());
}

TEST_CASE("palette in the browser: Ctrl+K, Ctrl+F and Ctrl+S switch between their cards") {
    PatternFixture f;
    auto& palette = f.browser.command_palette();
    f.press(key(XKB_KEY_s, kCtrl));
    REQUIRE(palette.external());
    f.press(key(XKB_KEY_f, kCtrl));
    CHECK(palette.is_open());
    CHECK(f.browser.file_finder() != nullptr);
    f.press(key(XKB_KEY_s, kCtrl));
    CHECK(palette.is_open());
    CHECK(f.browser.file_finder() == nullptr);
    f.press(key(XKB_KEY_k, kCtrl));
    CHECK(palette.is_open());
    CHECK_FALSE(palette.external());
    f.press(key(XKB_KEY_s, kCtrl));
    CHECK(palette.external());
    f.press(key(XKB_KEY_k, kCtrl));
    f.press(key(XKB_KEY_k, kCtrl));
    CHECK_FALSE(palette.is_open());
}

TEST_CASE("palette in the browser: a space is typed in a pattern") {
    PatternFixture f;
    f.press(key(XKB_KEY_s, kCtrl));
    f.type("IMG 0*");
    CHECK(f.browser.command_palette().query() == "IMG 0*");
    CHECK(f.browser.command_palette().status() == "1 of 6 match");
    f.type("z");
    CHECK(f.browser.command_palette().status() == "None of 6 match");
    CHECK(f.browser.command_palette().items().empty());
}

TEST_CASE("palette in the browser: a space is typed too with the keyboard on a pattern's row") {
    PatternFixture f;
    auto& palette = f.browser.command_palette();
    f.press(key(XKB_KEY_s, kCtrl));
    f.type("IMG");
    f.press(key(XKB_KEY_Down));
    REQUIRE(palette.in_list());
    REQUIRE(palette.highlighted().has_value());
    f.press(key(XKB_KEY_space, {}, " "));
    CHECK(palette.query() == "IMG ");
    CHECK_FALSE(palette.in_list());
    f.type("0*");
    CHECK(palette.status() == "1 of 6 match");
}

TEST_CASE("palette in the browser: Add to the Selection only when something else is selected") {
    PatternFixture f;
    auto& palette = f.browser.command_palette();
    f.folder()->select_name("P1.ORF");
    f.press(key(XKB_KEY_s, kCtrl));
    f.type("*.orf");
    CHECK(palette.items().size() == 1);
    f.press(key(XKB_KEY_Escape));
    f.folder()->select_name("sub");
    f.press(key(XKB_KEY_s, kCtrl));
    f.type("*.orf");
    REQUIRE(palette.items().size() == 2);
    f.press(key(XKB_KEY_Down));
    f.press(key(XKB_KEY_Return));
    CHECK(f.folder()->selected_count() == 3);
}

TEST_CASE("palette in the browser: Set Default Application picks an app or stays hidden") {
    Fixture f;
    std::ofstream{f.a / "two.txt"} << "2";
    std::ofstream{f.a / "photo.png"} << "png";
    REQUIRE(run_until(
        f.loop, [&f] { return f.browser.columns().focused_folder()->entries().size() == 4; }));

    std::string saved_mime;
    std::string saved_app;
    f.browser.set_open_with_handlers(
        [](const fs::path& /*directory*/, const nordend::fs::Entry& /*entry*/,
           const std::function<void(Browser::AppChoices)>& done) {
            done({.mime = "text/plain",
                  .apps = {{.id = "viewer.desktop", .name = "Viewer", .is_default = true},
                           {.id = "editor.desktop", .name = "Editor"}}});
        },
        [](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& /*files*/,
           const std::string& /*app_id*/) {});
    f.browser.set_default_app_handler([&](std::string mime_type, std::string app_id) {
        saved_mime = std::move(mime_type);
        saved_app = std::move(app_id);
    });

    auto folder = f.browser.columns().focused_folder();
    // On a folder: hidden.
    folder->select_name("sub");
    CHECK_FALSE(f.ids().contains("command:set_default"));

    // On a single file: offered next to Open With… and saves the chosen app.
    folder->select_name("one.txt");
    CHECK(f.ids().contains("command:open_with"));
    CHECK(f.ids().contains("command:set_default"));
    REQUIRE(f.press(key(XKB_KEY_k, kCtrl)));
    f.browser.command_palette().set_query("set default");
    REQUIRE(f.browser.command_palette().highlighted());
    f.press(key(XKB_KEY_Return));
    REQUIRE(f.browser.command_palette().is_open());
    REQUIRE(f.browser.command_palette().items().size() == 2);
    CHECK(f.browser.command_palette().items()[0].label == "Viewer (default)");
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(f.browser.command_palette().is_open());
    CHECK(saved_mime == "text/plain");
    CHECK(saved_app == "editor.desktop");

    // Escape cancels without calling the handler.
    saved_app.clear();
    REQUIRE(f.press(key(XKB_KEY_k, kCtrl)));
    f.browser.command_palette().set_query("set default");
    f.press(key(XKB_KEY_Return));
    REQUIRE(f.browser.command_palette().is_open());
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.command_palette().is_open());
    CHECK(saved_app.empty());

    // Several files of different types: hidden.
    folder->set_cursor(std::nullopt);
    const auto& entries = folder->entries();
    const auto pick_name = [&](std::string_view name) {
        const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        folder->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                           nordend::views::SelectMode::toggle);
    };
    pick_name("one.txt");
    pick_name("photo.png");
    CHECK_FALSE(f.ids().contains("command:set_default"));

    // Several files of the same type: offered.
    folder->set_cursor(std::nullopt);
    pick_name("one.txt");
    pick_name("two.txt");
    CHECK(f.ids().contains("command:set_default"));

    // Inside an archive, on a file (not the "docs" folder): hidden.
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.dir.path / "basic.zip");
    f.browser.open(f.dir.path / "basic.zip");
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] {
        const auto cur = f.browser.columns().focused_folder();
        return cur && !cur->entries().empty();
    }));
    const auto archive_folder = f.browser.columns().focused_folder();
    archive_folder->select_name("a.txt");
    REQUIRE(archive_folder->cursor_entry() != nullptr);
    REQUIRE_FALSE(archive_folder->cursor_entry()->is_directory());
    CHECK_FALSE(f.ids().contains("command:open_with"));
    CHECK_FALSE(f.ids().contains("command:set_default"));

    // Inside an archive on a folder too: Open With… stays hidden.
    archive_folder->select_name("docs");
    REQUIRE(archive_folder->cursor_entry() != nullptr);
    REQUIRE(archive_folder->cursor_entry()->is_directory());
    CHECK_FALSE(f.ids().contains("command:open_with"));
    CHECK_FALSE(f.ids().contains("command:set_default"));

    // In --pick: hidden.
    f.browser.open(f.a);
    REQUIRE(f.settle());
    f.browser.columns().focused_folder()->select_name("one.txt");
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    CHECK_FALSE(f.ids().contains("command:set_default"));
}

TEST_CASE("find files: a click on Show All Results opens them") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 700;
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
    Fixture f;
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    CommandPalette& palette = f.browser.command_palette();
    CHECK(f.press(key(XKB_KEY_f, kCtrl)));
    draw();
    CHECK(palette.more_bounds().empty());  // nothing typed
    palette.set_query("a");
    draw();
    const nordend::ui::Rect button = palette.more_bounds();
    REQUIRE_FALSE(button.empty());
    using Kind = nordend::ui::PointerEvent::Kind;
    for (const Kind kind : {Kind::motion, Kind::press, Kind::release}) {
        f.browser.pointer({.kind = kind,
                           .x = button.x + (button.width / 2.0F),
                           .y = button.y + (button.height / 2.0F),
                           .button = nordend::ui::PointerButton::left,
                           .click_count = 1,
                           .modifiers = {}},
                          Browser::Clock::now());
    }
    CHECK_FALSE(palette.is_open());
    CHECK(f.browser.tab_titles().front() == "Results for “a”");
}

namespace {

nordend::fs::Place network_share(std::string uri, std::string scheme, std::string host,
                                 std::string label, bool bookmarked = true, bool mounted = false,
                                 std::filesystem::path mount_point = {}) {
    nordend::fs::Place place;
    place.section = nordend::fs::Place::Section::network;
    place.label = std::move(label);
    place.path = mount_point;
    place.icon = "server";
    place.disk.mounted = false;
    place.network.uri = std::move(uri);
    place.network.scheme = std::move(scheme);
    place.network.host = std::move(host);
    place.network.mount_point = std::move(mount_point);
    place.network.mounted = mounted;
    place.network.bookmarked = bookmarked;
    if (mounted) {
        place.network.dbus_id = ":1.99";
        place.network.object_path = "/org/gtk/vfs/mount/1";
    }
    return place;
}

const PaletteItem* find_item(const std::vector<PaletteItem>& items, std::string_view id) {
    const auto it = std::ranges::find(items, id, &PaletteItem::id);
    return it == items.end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE("palette: network share commands, Connect to Server, and Remove from Sidebar") {
    Fixture f;
    const fs::path bookmarks = f.dir.path / "bookmarks";
    const std::string nc_uri = "davs://alice@cloud.example/remote.php/dav/files/alice/";
    const std::string smb_uri = "smb://nas.local/Photos";
    std::ofstream{bookmarks} << nc_uri << " Cloud\n";
    f.browser.set_bookmarks_file(bookmarks);

    using nordend::views::NetworkShares;
    int unmounts = 0;
    f.browser.set_network_shares({
        .mount = [](std::string_view /*uri*/, const NetworkShares::MountCallbacks& /*cb*/,
                    NetworkShares::Mounted /*done*/) -> NetworkShares::MountId { return 1; },
        .cancel_mount = [](NetworkShares::MountId /*id*/) {},
        .unmount =
            [&](const std::string& /*dbus_id*/, const std::string& /*obj_path*/,
                NetworkShares::Done done) {
                ++unmounts;
                done({});
            },
    });

    const fs::path mount_dir = f.dir.path / "mounted-nc";
    fs::create_directories(mount_dir);
    f.browser.set_places({
        {.section = nordend::fs::Place::Section::places,
         .label = "Bee",
         .path = f.b,
         .icon = "folder",
         .disk = {}},
        network_share(nc_uri, "davs", "cloud.example", "Cloud", true, true, mount_dir),
        network_share(smb_uri, "smb", "nas.local", "Photos", false, true, f.b),
    });

    const std::vector<PaletteItem> items = f.browser.palette_items();
    const PaletteItem* const connect = find_item(items, "command:connect_server");
    REQUIRE(connect != nullptr);
    CHECK(connect->label == "Connect to Server…");

    const PaletteItem* const go_nc = find_item(items, "go:" + nc_uri);
    const PaletteItem* const disc_nc = find_item(items, "disconnect:" + nc_uri);
    const PaletteItem* const rem_nc = find_item(items, "remove_network:" + nc_uri);
    REQUIRE(go_nc != nullptr);
    REQUIRE(disc_nc != nullptr);
    REQUIRE(rem_nc != nullptr);
    CHECK(go_nc->label == "Go to Cloud");
    CHECK(disc_nc->label == "Disconnect Cloud");
    CHECK(rem_nc->label == "Remove Cloud from Sidebar");
    CHECK(go_nc->detail == "Nextcloud, cloud.example");
    CHECK(disc_nc->detail == "Nextcloud, cloud.example");
    CHECK(rem_nc->detail == "Nextcloud, cloud.example");

    // Unbookmarked share gets Go to and Disconnect, never Remove from Sidebar.
    CHECK(find_item(items, "go:" + smb_uri) != nullptr);
    CHECK(find_item(items, "disconnect:" + smb_uri) != nullptr);
    CHECK(find_item(items, "remove_network:" + smb_uri) == nullptr);

    // Local folder has no detail.
    const PaletteItem* const go_bee = find_item(items, "go:" + f.b.string());
    REQUIRE(go_bee != nullptr);
    CHECK(go_bee->detail.empty());

    // Connect to Server… opens the address bar empty with format hints; Ctrl+L stays pre-filled.
    f.run("connect to server");
    CHECK(f.browser.path_entry().active());
    CHECK(f.browser.path_entry().field().text().empty());
    CHECK(f.browser.path_entry().placeholder().find("smb://server/share") != std::string::npos);
    CHECK(f.browser.path_entry().placeholder().find("nextcloud://user@server") !=
          std::string::npos);
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(f.browser.path_entry().active());

    f.press(key(XKB_KEY_l, kCtrl));
    CHECK(f.browser.path_entry().active());
    CHECK_FALSE(f.browser.path_entry().field().text().empty());
    CHECK(f.browser.path_entry().placeholder().empty());
    f.press(key(XKB_KEY_Escape));

    // Remove Cloud from Sidebar removes only the bookmark without disconnecting.
    f.run("remove cloud from sidebar");
    REQUIRE(run_until(f.loop, [&] {
        std::ifstream in{bookmarks};
        std::ostringstream text;
        text << in.rdbuf();
        return !text.str().contains(nc_uri);
    }));
    CHECK(unmounts == 0);
}

TEST_CASE("palette: share detail kinds, disambiguation, search ranking, and row split") {
    Fixture f;
    const fs::path work_local = f.dir.path / "Work";
    const fs::path nextcloud_local = f.dir.path / "Nextcloud";
    fs::create_directories(work_local);
    fs::create_directories(nextcloud_local);

    const std::string nc_alice = "davs://alice@cloud.example/remote.php/dav/files/alice/";
    const std::string nc_bob = "davs://bob@cloud.example/remote.php/dav/files/bob/";
    const std::string dav_uri = "davs://dav.example/files";
    const std::string smb_a = "smb://nas.local/team/docs";
    const std::string smb_b = "smb://nas.local/archive/docs";
    const std::string sftp_uri = "sftp://dev@ssh.example/srv";
    const std::string ftp_uri = "ftp://ftp.example/pub";

    f.browser.set_places({
        {.section = nordend::fs::Place::Section::bookmarks,
         .label = "Work",
         .path = work_local,
         .icon = "bookmark",
         .disk = {}},
        {.section = nordend::fs::Place::Section::bookmarks,
         .label = "Nextcloud",
         .path = nextcloud_local,
         .icon = "bookmark",
         .disk = {}},
        network_share(nc_alice, "davs", "cloud.example", "Work", true, false),
        network_share(nc_bob, "davs", "cloud.example", "Work", true, false),
        network_share(dav_uri, "davs", "dav.example", "Files", true, false),
        network_share(smb_a, "smb", "nas.local", "Docs", true, false),
        network_share(smb_b, "smb", "nas.local", "Docs", true, false),
        network_share(sftp_uri, "sftp", "ssh.example", "Server", true, false),
        network_share(ftp_uri, "ftp", "ftp.example", "Pub", true, false),
    });

    const std::vector<PaletteItem> items = f.browser.palette_items();
    const auto detail_of = [&items](std::string_view id) -> std::string {
        const PaletteItem* const item = find_item(items, id);
        REQUIRE(item != nullptr);
        return item->detail;
    };
    CHECK(detail_of("go:" + work_local.string()).empty());
    CHECK(detail_of("go:" + nc_alice) == "Nextcloud, alice@cloud.example");
    CHECK(detail_of("go:" + nc_bob) == "Nextcloud, bob@cloud.example");
    CHECK(detail_of("go:" + dav_uri) == "WebDAV, dav.example");
    CHECK(detail_of("go:" + smb_a) == "Samba, nas.local/team/docs");
    CHECK(detail_of("go:" + smb_b) == "Samba, nas.local/archive/docs");
    CHECK(detail_of("go:" + sftp_uri) == "SFTP, ssh.example");
    CHECK(detail_of("go:" + ftp_uri) == "FTP, ftp.example");

    // Searching "nextcloud" finds all Nextcloud items via detail, with label match ranked above.
    f.browser.open_palette();
    auto& palette = f.browser.command_palette();
    palette.set_query("nextcloud");
    REQUIRE(palette.shown().size() >= 5);
    CHECK(palette.items()[palette.shown().front()].id == "go:" + nextcloud_local.string());
    std::set<std::string> matched_ids;
    for (const std::size_t idx : palette.shown()) {
        matched_ids.insert(palette.items()[idx].id);
    }
    CHECK(matched_ids.contains("go:" + nc_alice));
    CHECK(matched_ids.contains("remove_network:" + nc_alice));
    CHECK(matched_ids.contains("go:" + nc_bob));

    // Folder and share with the same name: multi-term query narrows to the share.
    palette.set_query("work nextcloud");
    matched_ids.clear();
    for (const std::size_t idx : palette.shown()) {
        matched_ids.insert(palette.items()[idx].id);
    }
    CHECK_FALSE(matched_ids.contains("go:" + work_local.string()));
    CHECK(matched_ids.contains("go:" + nc_alice));
    CHECK(matched_ids.contains("go:" + nc_bob));
    palette.close();

    // Long detail truncates without covering the label.
    const auto room = nordend::views::split_palette_row(500.0F, 120.0F, 600.0F, 32.0F);
    CHECK(room.label >= 120.0F);
    CHECK(room.detail > 0.0F);
    CHECK(room.label + room.detail + 32.0F <= 500.01F);
    const auto both_long = nordend::views::split_palette_row(500.0F, 400.0F, 400.0F, 32.0F);
    CHECK(both_long.label >= 275.0F);
    CHECK(both_long.detail > 0.0F);
    CHECK(both_long.label + both_long.detail + 32.0F <= 500.01F);
    const auto tiny = nordend::views::split_palette_row(100.0F, 80.0F, 200.0F, 32.0F);
    CHECK(tiny.detail == 0.0F);
    CHECK(tiny.label == 100.0F);
}

TEST_CASE("palette: malicious server name strips controls, bidi overrides, and passwords") {
    Fixture f;
    const std::string bad_uri =
        "smb://alice:SuperSecretPass@evil%E2%80%AE%0Ahost.example/sh%E2%80%AEare";
    auto bad_place = network_share(bad_uri, "smb", "evil\xE2\x80\xAE\r\nhost.example",
                                   "Bad\xE2\x80\xAE\x1BShare", true, true, f.b);
    f.browser.set_places({bad_place});

    const std::vector<PaletteItem> items = f.browser.palette_items();
    const PaletteItem* const go = find_item(items, "go:" + bad_uri);
    REQUIRE(go != nullptr);
    CHECK(go->detail == "Samba, evilhost.example");
    CHECK(go->detail.find("SuperSecretPass") == std::string::npos);
    CHECK(go->detail.find("\xE2\x80\xAE") == std::string::npos);
    CHECK(go->detail.find('\n') == std::string::npos);
    CHECK(go->detail.find('\r') == std::string::npos);
    CHECK(go->label == "Go to BadShare");
    CHECK(go->label.find("\xE2\x80\xAE") == std::string::npos);
    CHECK(go->label.find('\x1B') == std::string::npos);
}

TEST_CASE("palette: file picker keeps only allowed network sidebar actions") {
    Fixture f;
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    const std::string bookmarked_uri = "sftp://dev@ssh.example/srv";
    const std::string typed_uri = "smb://nas.local/temp";
    f.browser.set_places({
        network_share(bookmarked_uri, "sftp", "ssh.example", "Server", true, true, f.b),
        network_share(typed_uri, "smb", "nas.local", "Temp", false, true, f.b),
    });
    const std::set<std::string> ids = f.ids();
    CHECK(ids.contains("command:connect_server"));
    CHECK(ids.contains("go:" + bookmarked_uri));
    CHECK(ids.contains("disconnect:" + bookmarked_uri));
    CHECK(ids.contains("remove_network:" + bookmarked_uri));
    CHECK(ids.contains("go:" + typed_uri));
    CHECK(ids.contains("disconnect:" + typed_uri));
    CHECK_FALSE(ids.contains("remove_network:" + typed_uri));
}

TEST_CASE(
    "palette in the browser: Open With and Open in New Tabs keep listing order with hidden and "
    "search entries") {
    Fixture f;
    fs::create_directories(f.a / ".hidden_dir");
    fs::create_directories(f.a / "dir_a" / "nest1");
    fs::create_directories(f.a / "dir_b" / "nest2");
    std::ofstream{f.a / ".dot.txt"} << "d";
    std::ofstream{f.a / "two.txt"} << "2";
    std::ofstream{f.a / "z.txt"} << "z";
    std::ofstream{f.a / "dir_a" / "x.txt"} << "x";
    std::ofstream{f.a / "dir_b" / "y.txt"} << "y";

    std::vector<std::string> opened;
    f.browser.set_open_with_handlers(
        [](const fs::path& /*directory*/, const nordend::fs::Entry& /*entry*/,
           const std::function<void(Browser::AppChoices)>& done) {
            done({.mime = "text/plain",
                  .apps = {{.id = "viewer.desktop", .name = "Viewer", .is_default = true}}});
        },
        [&](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& files,
            const std::string& /*app_id*/) {
            opened.clear();
            for (const nordend::fs::Entry& file : files) {
                opened.push_back(file.name);
            }
        });

    f.browser.set_mode(Browser::Mode::details);
    f.browser.set_show_hidden(true);
    REQUIRE(f.settle());
    const auto select_names = [&](const std::vector<std::string>& names) {
        const auto folder = f.browser.details().folder();
        REQUIRE(folder != nullptr);
        folder->set_cursor(std::nullopt);
        for (const std::string& name : names) {
            const auto& entries = folder->entries();
            const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
            REQUIRE(it != entries.end());
            folder->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                               nordend::views::SelectMode::toggle);
        }
    };
    const auto run_item = [&](std::string_view id) {
        const std::vector<PaletteItem> items = f.browser.palette_items();
        const PaletteItem* const found = find_item(items, id);
        REQUIRE(found != nullptr);
        found->action();
    };

    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, ".dot.txt", &nordend::fs::Entry::name) != entries.end() &&
               std::ranges::find(entries, "z.txt", &nordend::fs::Entry::name) != entries.end() &&
               std::ranges::find(entries, ".hidden_dir", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b", &nordend::fs::Entry::name) != entries.end();
    }));

    // Non-contiguous files including a hidden file, selected out of order.
    select_names({"z.txt", ".dot.txt", "one.txt"});
    run_item("command:open_with");
    REQUIRE(f.browser.command_palette().is_open());
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK(opened == std::vector<std::string>{".dot.txt", "one.txt", "z.txt"});

    // Non-contiguous folders including a hidden folder: Open in New Tabs.
    const std::size_t tabs_before = f.browser.tab_count();
    select_names({"dir_b", ".hidden_dir"});
    run_item("command:open_tab");
    REQUIRE(f.settle());
    REQUIRE(f.browser.tab_count() == tabs_before + 2);
    f.browser.select_tab(tabs_before);
    REQUIRE(f.settle());
    CHECK(f.browser.details().folder()->path() == f.a / ".hidden_dir");
    f.browser.select_tab(tabs_before + 1);
    REQUIRE(f.settle());
    CHECK(f.browser.details().folder()->path() == f.a / "dir_b");
    f.browser.select_tab(0);
    REQUIRE(f.settle());

    // Search results (names with paths): Open With and Open in New Tabs.
    f.browser.open(nordend::fs::search_path(f.a, "txt"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, "dir_a/x.txt", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b/y.txt", &nordend::fs::Entry::name) !=
                   entries.end();
    }));
    select_names({"dir_b/y.txt", "dir_a/x.txt"});
    run_item("command:open_with");
    REQUIRE(f.browser.command_palette().is_open());
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK(opened == std::vector<std::string>{"dir_a/x.txt", "dir_b/y.txt"});

    f.browser.open(nordend::fs::search_path(f.a, "nest"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, "dir_a/nest1", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b/nest2", &nordend::fs::Entry::name) !=
                   entries.end();
    }));
    const std::size_t tabs_before_search = f.browser.tab_count();
    select_names({"dir_b/nest2", "dir_a/nest1"});
    run_item("command:open_tab");
    REQUIRE(f.settle());
    REQUIRE(f.browser.tab_count() == tabs_before_search + 2);
    f.browser.select_tab(1);
    REQUIRE(f.settle());
    CHECK(f.browser.details().folder()->path() == f.a / "dir_a" / "nest1");
    f.browser.select_tab(2);
    REQUIRE(f.settle());
    CHECK(f.browser.details().folder()->path() == f.a / "dir_b" / "nest2");
}
