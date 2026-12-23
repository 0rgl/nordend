#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/list_size.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::CursorShape;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::views::Browser;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

constexpr std::int32_t kWidth = 1000;
constexpr std::int32_t kHeight = 700;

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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

constexpr Modifiers kCtrl{.ctrl = true};
constexpr Modifiers kCtrlShift{.ctrl = true, .shift = true};
constexpr Modifiers kAlt{.alt = true};

std::unique_ptr<nordend::ui::Offscreen> offscreen() {
    try {
        return std::make_unique<nordend::ui::Offscreen>(kWidth, kHeight);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

// a/{one.txt, sub/}, b/{two.txt}, in the columns at a.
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
        std::ofstream{b / "two.txt"} << "2";
        browser.set_home_trash(dir.path / "Trash");
        browser.open(a);
        REQUIRE(settle());
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) {
        const bool handled = browser.key(event, Browser::Clock::now());
        REQUIRE(settle());
        return handled;
    }
};

}  // namespace

TEST_CASE("tabs: Ctrl+T, Ctrl+Tab, Ctrl+Shift+Tab, Alt+1…9, Ctrl+W; the last tab stays") {
    Fixture f;
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.press(key(XKB_KEY_w, kCtrl)));  // the last tab: nothing
    CHECK(f.browser.tab_count() == 1);

    // A new tab on the folder shown, shown at once.
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.browser.tab_count() == 2);
    CHECK(f.browser.active_tab() == 1);
    CHECK(f.browser.tab_titles() == Names{"a", "a"});
    f.browser.open(f.b);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"a", "b"});

    // Round and round.
    CHECK(f.press(key(XKB_KEY_Tab, kCtrl)));
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.columns().focused_folder()->path() == f.a);
    CHECK(f.press(key(XKB_KEY_ISO_Left_Tab, kCtrlShift)));
    CHECK(f.browser.active_tab() == 1);
    CHECK(f.press(key(XKB_KEY_Tab, kCtrl)));
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.press(key(XKB_KEY_2, kAlt)));
    CHECK(f.browser.active_tab() == 1);
    CHECK(f.press(key(XKB_KEY_9, kAlt)));  // no ninth tab: nothing
    CHECK(f.browser.active_tab() == 1);

    // Closing the tab shown: the one before comes when it was the last.
    CHECK(f.press(key(XKB_KEY_w, kCtrl)));
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.tab_titles() == Names{"a"});
}

TEST_CASE("tabs: each has its view and history; the order and hidden files are the window's") {
    Fixture f;
    f.browser.set_mode(Browser::Mode::grid);
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));  // in the grid too
    CHECK(f.browser.mode() == Browser::Mode::grid);
    f.browser.open(f.b);
    REQUIRE(f.settle());
    f.browser.set_mode(Browser::Mode::details);
    CHECK(f.browser.history().size() == 2);  // a, then b

    f.browser.select_tab(0);
    CHECK(f.browser.mode() == Browser::Mode::grid);
    CHECK(f.browser.history().size() == 1);
    CHECK(f.browser.grid().folder()->path() == f.a);

    // The window's order and hidden files reach every tab, those made later too.
    f.browser.set_sort(nordend::fs::SortKey::size, true);
    f.browser.set_show_hidden(true);
    f.browser.select_tab(1);
    CHECK(f.browser.sort_order().key == nordend::fs::SortKey::size);
    CHECK(f.browser.sort_order().descending);
    CHECK(f.browser.details().folder()->order().key == nordend::fs::SortKey::size);
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.browser.details().order().key == nordend::fs::SortKey::size);
    CHECK(f.browser.details().folder()->order().descending);

    // Back in the second tab goes through its own history only.
    f.browser.select_tab(1);
    CHECK(f.press(key(XKB_KEY_Left, kAlt)));
    CHECK(f.browser.details().folder()->path() == f.a);
    f.browser.select_tab(0);
    CHECK(f.browser.history_index() == 0);
}

TEST_CASE("tabs: opened behind the one shown, right after it; a closed tab gives its place") {
    Fixture f;
    f.browser.open_tab(f.b, false);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == 2);
    CHECK(f.browser.active_tab() == 0);  // still here
    CHECK(f.browser.status_bar().message() == "Opened “b” in a new tab");
    f.browser.open_tab(f.a / "sub", false);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"a", "sub", "b"});
    CHECK(f.browser.active_tab() == 0);

    // Closing the tab shown: the one after it takes its place.
    f.browser.select_tab(1);
    f.browser.close_tab(1);
    CHECK(f.browser.tab_titles() == Names{"a", "b"});
    CHECK(f.browser.active_tab() == 1);
    // A tab before the one shown: the one shown stays.
    f.browser.close_tab(0);
    CHECK(f.browser.tab_titles() == Names{"b"});
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.columns().focused_folder()->path() == f.b);
}

TEST_CASE("tabs: Open in New Tab, one folder or several, behind the tab shown") {
    Fixture f;
    fs::create_directories(f.a / "more");
    REQUIRE(run_until(f.loop, [&f] {
        const auto& entries = f.browser.columns().focused_folder()->entries();
        return std::ranges::find(entries, "more", &nordend::fs::Entry::name) != entries.end();
    }));
    const auto select = [&f](const Names& names) {
        const std::shared_ptr<nordend::views::Folder> folder = f.browser.columns().focused_folder();
        folder->set_cursor(std::nullopt);
        for (const std::string& name : names) {
            const auto& entries = folder->entries();
            const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
            REQUIRE(it != entries.end());
            folder->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                               nordend::views::SelectMode::toggle);
        }
    };
    // The label of the menu's item called id (empty: none), and choosing it.
    const auto label = [&f](const std::string& id) {
        for (const nordend::views::MenuItem& each : f.browser.context_menu().items()) {
            if (each.id == id) {
                return each.label;
            }
        }
        return std::string{};
    };
    const auto choose = [&f](const std::string& id) {
        std::function<void()> action;
        for (const nordend::views::MenuItem& each : f.browser.context_menu().items()) {
            if (each.id == id) {
                action = each.action;
            }
        }
        f.browser.context_menu().close();
        REQUIRE(action);
        action();
        REQUIRE(f.settle());
    };

    // A file: no such item. A folder: one tab.
    select({"one.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(label("open_tab").empty());
    f.browser.context_menu().close();
    select({"sub"});
    f.browser.open_menu(100, 100, false);
    CHECK(label("open_tab") == "Open in New Tab");
    choose("open_tab");
    CHECK(f.browser.tab_titles() == Names{"a", "sub"});
    CHECK(f.browser.active_tab() == 0);

    // Two folders: two tabs, in their order, right after the one shown.
    select({"more", "sub"});
    f.browser.open_menu(100, 100, false);
    CHECK(label("open_tab") == "Open in New Tabs");
    choose("open_tab");
    CHECK(f.browser.tab_titles() == Names{"a", "more", "sub", "sub"});
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.status_bar().message() == "Opened 2 folders in new tabs");
}

TEST_CASE("tabs: closed while a name is edited, the rename still lands") {
    Fixture f;
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.press(key(XKB_KEY_Down)));  // the cursor on sub (folders first)
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    f.browser.key(key(XKB_KEY_End), Browser::Clock::now());
    KeyEvent typed = key(XKB_KEY_2);
    typed.text = "2";
    f.browser.key(typed, Browser::Clock::now());
    // Ctrl+W is the field's meanwhile; the tab's × closes it, keeping the name typed. Its columns
    // go with it: the folder, held by the rename, reports to nothing.
    f.browser.key(key(XKB_KEY_w, kCtrl), Browser::Clock::now());
    CHECK(f.browser.tab_count() == 2);
    f.browser.close_tab(1);
    CHECK(f.browser.tab_count() == 1);
    REQUIRE(run_until(f.loop, [&f] { return fs::exists(f.a / "sub2"); }));
    REQUIRE(f.settle());
    CHECK(f.browser.columns().focused_folder()->path() == f.a);

    // A folder kept past its tab: moving its cursor tells no columns (ASan would see them gone).
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    const std::shared_ptr<nordend::views::Folder> held = f.browser.columns().focused_folder();
    f.browser.close_tab(1);
    held->set_cursor(0);
    CHECK(held->cursor() == 0);
}

TEST_CASE("tabs: the bar with two tabs; a click shows one, its × or a middle click closes it") {
    Fixture f;
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto draw = [&] {
        renderer.begin_frame(kWidth, kHeight, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, kWidth, kHeight}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    const auto click = [&f](const nordend::ui::Rect& rect, PointerButton button) {
        const float x = rect.x + (rect.width / 2.0F);
        const float y = rect.y + (rect.height / 2.0F);
        f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = x, .y = y},
                          Browser::Clock::now());
        f.browser.pointer(
            {.kind = PointerEvent::Kind::press, .x = x, .y = y, .button = button, .click_count = 1},
            Browser::Clock::now());
        f.browser.pointer({.kind = PointerEvent::Kind::release, .x = x, .y = y, .button = button},
                          Browser::Clock::now());
    };
    const nordend::views::TabBar& bar = f.browser.tab_bar();

    draw();
    CHECK(bar.tab_rects().empty());  // one tab: no bar
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    draw();
    REQUIRE(bar.tab_rects().size() == 2);
    const nordend::ui::Rect first = bar.tab_rects()[0];
    CHECK(f.browser.cursor_at(first.x + 20.0F, first.y + 10.0F) == CursorShape::pointer);
    // The path and the view moved down under the bar, back and forward first.
    CHECK(f.browser.breadcrumb().claims(first.right() - 4.0F, first.bottom() + 5.0F));

    click(first, PointerButton::left);
    CHECK(f.browser.active_tab() == 0);
    draw();
    click(bar.close_rects()[1], PointerButton::left);  // the second tab's ×
    CHECK(f.browser.tab_count() == 1);
    draw();
    CHECK(bar.tab_rects().empty());

    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    draw();
    click(bar.tab_rects()[0], PointerButton::middle);
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.active_tab() == 0);

    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    draw();
    click(bar.add_rect(), PointerButton::left);  // the +
    CHECK(f.browser.tab_count() == 3);
    CHECK(f.browser.active_tab() == 2);

    // A middle click on a folder in a view: a tab behind; on a file, nothing.
    f.browser.close_tab(2);
    f.browser.close_tab(1);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());
    draw();
    const auto row_of = [&f](const std::string& name) -> std::optional<nordend::ui::Rect> {
        for (float y = 1.0F; y < kHeight; y += 2.0F) {
            for (float x = 300.0F; x < kWidth; x += 40.0F) {
                if (const auto hit = f.browser.details().hit(x, y);
                    hit && hit->entry && hit->folder->entries()[*hit->entry].name == name) {
                    return nordend::ui::Rect{x, y, 1.0F, 1.0F};
                }
            }
        }
        return std::nullopt;
    };
    const std::optional<nordend::ui::Rect> sub = row_of("sub");
    const std::optional<nordend::ui::Rect> one = row_of("one.txt");
    REQUIRE(sub);
    REQUIRE(one);
    click(one.value_or(nordend::ui::Rect{}), PointerButton::middle);
    CHECK(f.browser.tab_count() == 1);
    click(sub.value_or(nordend::ui::Rect{}), PointerButton::middle);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"a", "sub"});
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.details().folder()->path() == f.a);  // still here

    // On a folder of the selection: every selected folder, files left out.
    f.browser.close_tab(1);
    fs::create_directories(f.a / "more");
    REQUIRE(run_until(f.loop, [&f] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, "more", &nordend::fs::Entry::name) != entries.end();
    }));
    REQUIRE(f.settle());
    draw();
    const std::shared_ptr<nordend::views::Folder> shown = f.browser.details().folder();
    shown->set_cursor(std::nullopt);
    for (const char* name : {"more", "sub", "one.txt"}) {
        const auto& entries = shown->entries();
        const auto it = std::ranges::find(entries, std::string{name}, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        shown->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                          nordend::views::SelectMode::toggle);
    }
    draw();
    const std::optional<nordend::ui::Rect> selected = row_of("sub");
    REQUIRE(selected);
    click(selected.value_or(nordend::ui::Rect{}), PointerButton::middle);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"a", "more", "sub"});
    CHECK(f.browser.active_tab() == 0);
}

TEST_CASE("zoom: the lists grow and shrink together, in every tab; the cursor's row stays") {
    Fixture f;
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto draw = [&] {
        renderer.begin_frame(kWidth, kHeight, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, kWidth, kHeight}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    using nordend::views::kListSizes;
    using nordend::views::kUsualListSize;
    // Enough entries to scroll, the cursor far down.
    for (int i = 0; i < 60; ++i) {
        std::ofstream{f.a / std::format("file {:02}.txt", i)} << i;
    }
    REQUIRE(run_until(
        f.loop, [&f] { return f.browser.columns().focused_folder()->entries().size() == 62; }));
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());
    draw();
    CHECK(f.press(key(XKB_KEY_End)));  // the view follows the keyboard: the cursor in sight
    for (int i = 0; i < 30; ++i) {     // the cursor halfway down the view
        f.browser.key(key(XKB_KEY_Up), Browser::Clock::now());
    }
    const auto still = [&] {  // drawn until the scroll animation has arrived
        REQUIRE(run_until(f.loop, [&] {
            draw();
            return !f.browser.animating();
        }));
    };
    still();
    const auto anchor = [&f] { return f.browser.details().cursor_anchor(); };
    REQUIRE(anchor());
    const float before = anchor().value_or(std::pair{0.0F, 0.0F}).second;

    CHECK(f.press(key(XKB_KEY_plus, kCtrl)));  // larger
    still();
    CHECK(f.browser.details().list_size() == kUsualListSize + 1);
    CHECK(f.browser.columns().list_size() == kUsualListSize + 1);  // the columns too
    REQUIRE(anchor());
    // The cursor's row on the same height, give or take a pixel.
    CHECK(std::abs(anchor().value_or(std::pair{0.0F, 0.0F}).second - before) <= 8.0F);
    CHECK(f.browser.state().list_size == kUsualListSize + 1);

    // A new tab takes the size of the one it comes from; a zoom there is its own.
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.browser.details().list_size() == kUsualListSize + 1);
    f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 500.0F, .y = 400.0F},
                      Browser::Clock::now());
    f.browser.pointer({.kind = PointerEvent::Kind::scroll,
                       .x = 500.0F,
                       .y = 400.0F,
                       .wheel_y = -1.0F,
                       .modifiers = kCtrl},
                      Browser::Clock::now());  // Ctrl+wheel up
    CHECK(f.browser.details().list_size() == kUsualListSize + 2);
    f.browser.select_tab(0);
    CHECK(f.browser.details().list_size() == kUsualListSize + 1);  // as it was
    CHECK(f.browser.columns().list_size() == kUsualListSize + 1);

    // Ctrl+0 back to the usual size; Ctrl+minus never below the smallest.
    CHECK(f.press(key(XKB_KEY_0, kCtrl)));
    CHECK(f.browser.details().list_size() == kUsualListSize);
    for (std::size_t i = 0; i < kListSizes.size() + 2; ++i) {
        f.press(key(XKB_KEY_minus, kCtrl));
    }
    CHECK(f.browser.details().list_size() == 0);
    f.browser.set_mode(Browser::Mode::columns);
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_plus, kCtrl)));  // in the columns too
    CHECK(f.browser.columns().list_size() == 1);
    CHECK(f.browser.columns().column(0).size() == kListSizes.at(1));
    CHECK(f.press(key(XKB_KEY_minus, kCtrl)));
    CHECK(f.browser.details().list_size() == 0);

    // The grid keeps its own size, a tab's too.
    f.browser.set_mode(Browser::Mode::grid);
    REQUIRE(f.settle());
    const float grid = f.browser.grid().icon_size();
    CHECK(f.press(key(XKB_KEY_plus, kCtrl)));
    CHECK(f.browser.grid().icon_size() > grid);
    CHECK(f.browser.details().list_size() == 0);  // the lists untouched
    const auto zoomed = static_cast<std::int32_t>(f.browser.grid().icon_size());
    f.browser.select_tab(1);
    f.browser.set_mode(Browser::Mode::grid);
    CHECK(f.browser.grid().icon_size() == grid);  // the other tab's grid as it was
    CHECK(f.browser.details().list_size() == kUsualListSize + 2);

    // Each tab's zoom in the state, back as it was.
    const nordend::views::State state = f.browser.state();
    REQUIRE(state.tabs.size() == 2);
    CHECK(state.tabs[0].list_size == std::optional<std::size_t>{0});
    CHECK(state.tabs[0].grid_icon == std::optional<std::int32_t>{zoomed});
    CHECK(state.tabs[1].list_size == std::optional<std::size_t>{kUsualListSize + 2});
    CHECK(state.tabs[1].grid_icon == std::optional<std::int32_t>{static_cast<std::int32_t>(grid)});
    Browser again{f.loop,    f.pool,
                  f.watcher, nordend::fs::MimeDatabase::load(),
                  [] {},     [](CursorShape /*shape*/) {}};
    again.apply(state);
    REQUIRE(again.restore_tabs(state.tabs, state.shown_tab, {.folder = f.dir.path, .opened = {}}));
    REQUIRE(run_until(f.loop, [&again] { return !again.loading(); }));
    CHECK(again.details().list_size() == kUsualListSize + 2);
    again.select_tab(0);
    CHECK(again.details().list_size() == 0);
    CHECK(static_cast<std::int32_t>(again.grid().icon_size()) == zoomed);
}

TEST_CASE("show items: each folder in a tab, the items selected; a folder in its parent") {
    Fixture f;
    std::ofstream{f.a / "three.txt"} << "3";
    f.browser.set_mode(Browser::Mode::details);
    f.browser.show_items(
        {f.a / "one.txt", f.b / "two.txt", f.a / "three.txt", f.dir.path / "gone" / "x.txt"},
        false);
    REQUIRE(f.settle());
    // Two folders: the first in the tab shown, the second in a new tab after it; "gone" left out.
    CHECK(f.browser.tab_count() == 2);
    CHECK(f.browser.active_tab() == 0);
    const auto selected = [&f] {
        const std::shared_ptr<nordend::views::Folder> folder = f.browser.details().folder();
        REQUIRE(folder);
        return std::pair{folder->path(), folder->selected_names()};
    };
    REQUIRE(run_until(f.loop, [&] { return selected().second.size() == 2; }));
    CHECK(selected().first == f.a);
    auto names = selected().second;
    std::ranges::sort(names);
    CHECK(names == std::vector<std::string>{"one.txt", "three.txt"});
    CHECK_FALSE(f.browser.info_pane().expanded());

    f.browser.select_tab(1);
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] { return !selected().second.empty(); }));
    CHECK(selected().first == f.b);
    CHECK(selected().second == std::vector<std::string>{"two.txt"});

    // A folder is shown selected in its parent; with details, the info pane opens up.
    f.browser.show_items({f.a / "sub"}, true);
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] { return !selected().second.empty(); }));
    CHECK(selected().first == f.a);
    CHECK(selected().second == std::vector<std::string>{"sub"});
    CHECK(f.browser.info_visible());
    CHECK(f.browser.info_pane().expanded());
}

TEST_CASE("tabs: Ctrl+Shift+T brings back the tab closed last, where it was and as it was") {
    Fixture f;
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    f.browser.set_mode(Browser::Mode::grid);
    f.browser.open(f.b);
    REQUIRE(f.settle());
    f.browser.open(f.a / "sub");
    REQUIRE(f.settle());
    f.browser.set_grid_size(1);
    const std::size_t steps = f.browser.history().size();
    const std::size_t here = f.browser.history_index();
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.browser.tab_count() == 3);
    f.browser.close_tab(1);  // the middle one, as its × does
    CHECK(f.browser.tab_count() == 2);
    CHECK(f.browser.closed_tab_count() == 1);

    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 3);
    CHECK(f.browser.active_tab() == 1);
    CHECK(f.browser.mode() == Browser::Mode::grid);
    CHECK(f.browser.grid().folder()->path() == f.a / "sub");
    CHECK(f.browser.grid().size_index() == 1);
    CHECK(f.browser.history().size() == steps);
    CHECK(f.browser.history_index() == here);
    CHECK(f.browser.closed_tab_count() == 0);
    f.browser.back();
    REQUIRE(f.settle());
    CHECK(f.browser.grid().folder()->path() == f.b);
}

TEST_CASE("tabs: closed tabs come back newest first; ten are kept") {
    Fixture f;
    for (int i = 0; i < 11; ++i) {
        fs::create_directories(f.dir.path / std::format("d{}", i));
        f.browser.open_tab(f.dir.path / std::format("d{}", i), true);
        REQUIRE(f.settle());
    }
    CHECK(f.browser.tab_count() == 12);
    for (int i = 0; i < 11; ++i) {
        f.browser.close_tab(1);
    }
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.closed_tab_count() == Browser::kMaxClosedTabs);
    std::vector<std::string> back;
    for (std::size_t i = 0; i < Browser::kMaxClosedTabs; ++i) {
        CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
        REQUIRE(f.browser.columns().focused_folder() != nullptr);
        back.push_back(f.browser.columns().focused_folder()->path().filename().string());
    }
    CHECK(f.browser.tab_count() == 11);
    CHECK(back ==
          std::vector<std::string>{"d10", "d9", "d8", "d7", "d6", "d5", "d4", "d3", "d2", "d1"});
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 11);
    CHECK(f.browser.status_bar().message() == "No closed tab to reopen");
}

TEST_CASE("tabs: a closed tab whose folder is gone is dropped, with a message") {
    Fixture f;
    f.browser.open_tab(f.b, true);
    REQUIRE(f.settle());
    f.browser.close_tab(1);
    fs::remove_all(f.b);
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.status_bar().message() == "b no longer exists");
    CHECK(f.browser.closed_tab_count() == 0);

    // Two closed, the newer one gone: the next Ctrl+Shift+T takes the one before it.
    fs::create_directories(f.b);
    f.browser.open_tab(f.b, true);
    REQUIRE(f.settle());
    f.browser.open_tab(f.a / "sub", true);
    REQUIRE(f.settle());
    f.browser.close_tab(1);  // b
    f.browser.close_tab(1);  // sub
    fs::remove_all(f.a / "sub");
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.status_bar().message() == "sub no longer exists");
    CHECK(f.browser.closed_tab_count() == 1);
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 2);
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    CHECK(f.browser.columns().focused_folder()->path() == f.b);
}

TEST_CASE("tabs: a tab closed by its × while another is shown keeps its last cursor") {
    Fixture f;
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.press(key(XKB_KEY_Down)));  // sub
    CHECK(f.press(key(XKB_KEY_Down)));  // one.txt
    REQUIRE(f.browser.columns().focused_folder()->cursor_entry() != nullptr);
    CHECK(f.browser.columns().focused_folder()->cursor_entry()->name == "one.txt");
    f.browser.select_tab(0);
    f.browser.close_tab(1);
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    CHECK(f.browser.columns().focused_folder()->path() == f.a);
    REQUIRE(f.browser.columns().focused_folder()->cursor_entry() != nullptr);
    CHECK(f.browser.columns().focused_folder()->cursor_entry()->name == "one.txt");
}

TEST_CASE("tabs: Ctrl+Shift+T in a name being edited is the field's") {
    Fixture f;
    f.browser.open_tab(f.b, true);
    REQUIRE(f.settle());
    f.browser.close_tab(1);
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    f.browser.key(key(XKB_KEY_T, kCtrlShift), Browser::Clock::now());
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.name_editor().active());
}

TEST_CASE("tabs: columns come back unfolded from their first folder") {
    Fixture f;
    fs::create_directories(f.a / "sub" / "deep");
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    CHECK(f.press(key(XKB_KEY_Down)));   // sub
    CHECK(f.press(key(XKB_KEY_Right)));  // into sub
    CHECK(f.press(key(XKB_KEY_Down)));   // deep
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    const fs::path shown = f.browser.columns().focused_folder()->path();
    CHECK(f.press(key(XKB_KEY_w, kCtrl)));
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.columns().column(0).folder().path() == f.a);
    CHECK(f.browser.columns().focused_folder()->path() == shown);
}

TEST_CASE("tabs: a tab on the trash comes back to the trash") {
    Fixture f;
    f.browser.open_tab(nordend::fs::trash_path(), true);
    REQUIRE(f.settle());
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    CHECK(f.browser.columns().focused_folder()->is_trash());
    f.browser.close_tab(1);
    CHECK(f.browser.closed_tab_count() == 1);
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 2);
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    CHECK(f.browser.columns().focused_folder()->is_trash());
    CHECK(f.browser.status_bar().message() != "trash:/// no longer exists");
    CHECK(f.browser.closed_tab_count() == 0);
}

TEST_CASE("tabs: a tab closed before its folder loaded comes back") {
    Fixture f;
    CHECK(f.browser.key(key(XKB_KEY_t, kCtrl), Browser::Clock::now()));
    CHECK(f.browser.key(key(XKB_KEY_w, kCtrl), Browser::Clock::now()));
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == 1);
    CHECK(f.browser.closed_tab_count() == 1);
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == 2);
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    CHECK(f.browser.columns().focused_folder()->path() == f.a);
}

TEST_CASE("tabs: a window opens at most 32; the rest are refused with a message, none is lost") {
    Fixture f;
    const std::string full = "A window can have at most 32 tabs";
    // Several folders at once: as many as there is room for.
    f.browser.open_tabs(std::vector<fs::path>(40, f.b));
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.status_bar().message() == full);

    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    f.browser.open_tab(f.a, true);
    f.browser.open_tab(f.a, false);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.active_tab() == 0);

    // A folder shown in no tab has nowhere to go: the tab shown keeps its own.
    f.browser.show_items({f.a / "one.txt", f.a / "sub" / "gone", f.b / "two.txt"}, false);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.columns().focused_folder()->path() == f.a);

    // One another program asks for is shown all the same, in the tab shown; Back returns.
    f.browser.open_or_select_tab(f.a / "sub");
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.active_tab() == 0);
    CHECK(f.browser.columns().focused_folder()->path() == f.a / "sub");
    f.browser.back();
    REQUIRE(f.settle());
    CHECK(f.browser.columns().focused_folder()->path() == f.a);

    // A closed tab waits until there is room for it.
    f.browser.close_tab(31);
    f.browser.open_tab(f.a, false);
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.closed_tab_count() == 1);
    CHECK(f.browser.status_bar().message() == full);
    f.browser.close_tab(1);
    f.browser.close_tab(1);
    CHECK(f.press(key(XKB_KEY_T, kCtrlShift)));
    CHECK(f.browser.tab_count() == Browser::kMaxTabs - 1);
}

TEST_CASE("tabs: a saved session with more than 32 comes back whole and opens no more") {
    Fixture f;
    nordend::views::State::Tab tab;
    tab.folder = f.b;
    f.browser.restore_tabs(std::vector<nordend::views::State::Tab>(40, tab), 39, {});
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == 40);
    CHECK(f.browser.active_tab() == 39);
    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    f.browser.open_tabs({f.a, f.b});
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == 40);
}

TEST_CASE("tabs: too many for the bar scroll; the one shown, the number and the + stay in view") {
    Fixture f;
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    Browser::Clock::time_point now = Browser::Clock::now();
    const nordend::views::TabBar& bar = f.browser.tab_bar();
    const auto draw = [&](std::int32_t width) {
        do {
            now += 16ms;
            renderer.begin_frame(width, kHeight, 1.0F, {});
            f.browser.draw(renderer, {0.0F, 0.0F, static_cast<float>(width), kHeight},
                           nordend::theme::Palette{}, icons, now);
            renderer.end_frame();
        } while (bar.animating());
    };
    const auto at = [&](PointerEvent::Kind kind, const nordend::ui::Rect& rect, float wheel) {
        f.browser.pointer({.kind = kind,
                           .x = rect.x + (rect.width / 2.0F),
                           .y = rect.y + (rect.height / 2.0F),
                           .button = PointerButton::left,
                           .click_count = 1,
                           .wheel_y = wheel},
                          now);
    };
    const auto click = [&](const nordend::ui::Rect& rect) {
        at(PointerEvent::Kind::motion, rect, 0.0F);
        at(PointerEvent::Kind::press, rect, 0.0F);
        at(PointerEvent::Kind::release, rect, 0.0F);
    };
    const auto in_view = [&](std::size_t index) {
        const nordend::ui::Rect& tab = bar.tab_rects().at(index);
        const nordend::ui::Rect& strip = bar.strip_rect();
        return tab.x >= strip.x - 0.5F && tab.right() <= strip.right() + 0.5F;
    };

    CHECK(f.press(key(XKB_KEY_t, kCtrl)));
    draw(kWidth);
    CHECK(bar.list_rect().empty());  // they fit: the + right after them
    CHECK(bar.add_rect().x < bar.tab_rects()[1].right() + 10.0F);

    f.browser.open_tabs(std::vector<fs::path>(18, f.b));
    REQUIRE(f.settle());
    draw(kWidth);
    REQUIRE(f.browser.tab_count() == 20);
    const nordend::ui::Rect add = bar.add_rect();
    const nordend::ui::Rect list = bar.list_rect();
    CHECK(add.right() <= kWidth);
    CHECK(list.right() < add.x);
    CHECK(bar.strip_rect().right() < list.x);
    CHECK(in_view(1));

    for (const std::size_t shown : {std::size_t{19}, std::size_t{0}, std::size_t{10}}) {
        f.browser.select_tab(shown);
        draw(kWidth);
        CHECK(in_view(shown));
        CHECK(bar.add_rect().x == add.x);
    }

    // The wheel looks elsewhere, and a click there takes the tab seen; scrolled out, none.
    at(PointerEvent::Kind::motion, bar.strip_rect(), 0.0F);
    at(PointerEvent::Kind::scroll, bar.strip_rect(), 100.0F);
    draw(kWidth);
    CHECK(in_view(19));
    CHECK_FALSE(in_view(10));
    CHECK(f.browser.active_tab() == 10);
    click(bar.tab_rects()[18]);
    CHECK(f.browser.active_tab() == 18);
    draw(kWidth);

    // Closing others far from the tab shown leaves the bar there, whichever side they are on.
    for (const std::size_t shown : {std::size_t{0}, std::size_t{19}}) {
        f.browser.select_tab(shown);
        draw(kWidth);
        at(PointerEvent::Kind::scroll, bar.strip_rect(), shown == 0 ? 6.0F : -6.0F);
        draw(kWidth);
        REQUIRE_FALSE(in_view(shown));
        const float before = bar.tab_rects()[10].x;
        f.browser.close_tab(shown == 0 ? 10 : 9);
        draw(kWidth);
        CHECK(std::abs(bar.tab_rects()[shown == 0 ? 10 : 9].x - before) <
              (shown == 0 ? 1.0F : 93.0F));
        CHECK_FALSE(in_view(f.browser.active_tab()));
        f.browser.open_tab(f.b, false);
        REQUIRE(f.settle());
        draw(kWidth);
        REQUIRE(f.browser.tab_count() == 20);
    }

    // A tab clicked while a flick still coasts stays in view.
    f.browser.select_tab(0);
    draw(kWidth);
    for (int i = 0; i < 5; ++i) {
        now += 10ms;
        f.browser.pointer({.kind = PointerEvent::Kind::scroll,
                           .x = bar.strip_rect().x + 50.0F,
                           .y = 10.0F,
                           .scroll_x = 30.0F,
                           .scroll_finger = true},
                          now);
    }
    f.browser.pointer({.kind = PointerEvent::Kind::scroll,
                       .x = bar.strip_rect().x + 50.0F,
                       .y = 10.0F,
                       .scroll_finger = true,
                       .scroll_stop = true},
                      now);
    REQUIRE(bar.animating());
    f.browser.select_tab(3);
    draw(kWidth);
    CHECK(in_view(3));
    f.browser.select_tab(18);
    draw(kWidth);

    // Picked again after scrolling away, the tab shown comes back into view.
    at(PointerEvent::Kind::scroll, bar.strip_rect(), -100.0F);
    draw(kWidth);
    REQUIRE_FALSE(in_view(18));
    f.browser.select_tab(18);
    draw(kWidth);
    CHECK(in_view(18));

    // A double click on a tab cut off at the edge does not close it as its × slides under it.
    f.browser.select_tab(0);
    draw(kWidth);
    const auto cut = std::ranges::find_if(bar.tab_rects(), [&](const nordend::ui::Rect& tab) {
        return tab.right() > bar.strip_rect().right();
    });
    REQUIRE(cut != bar.tab_rects().end());
    const auto index = static_cast<std::size_t>(cut - bar.tab_rects().begin());
    const nordend::ui::Rect half = *cut;
    const auto press = [&](float x, int count) {
        f.browser.pointer({.kind = PointerEvent::Kind::press,
                           .x = x,
                           .y = half.y + (half.height / 2.0F),
                           .button = PointerButton::left,
                           .click_count = count},
                          now);
        at(PointerEvent::Kind::release, bar.strip_rect(), 0.0F);
        draw(kWidth);
    };
    const float edge = bar.strip_rect().right() - 15.0F;
    REQUIRE(edge > half.x);
    press(edge, 1);
    CHECK(f.browser.active_tab() == index);
    press(edge, 2);
    CHECK(f.browser.tab_count() == 20);
    press(edge, 1);  // a click of its own does
    CHECK(f.browser.tab_count() == 19);
    f.browser.open_tab(f.b, false);
    REQUIRE(f.settle());
    f.browser.select_tab(18);
    draw(kWidth);

    // A narrower window keeps it in view; a closed tab before it too.
    draw(600);
    CHECK(in_view(18));
    f.browser.close_tab(0);
    draw(600);
    CHECK(in_view(17));

    // The number lists every tab, the one shown marked.
    draw(kWidth);
    click(bar.list_rect());
    REQUIRE(f.browser.context_menu().is_open());
    REQUIRE(f.browser.context_menu().items().size() == 19);
    CHECK(f.browser.context_menu().items()[17].checked);
    CHECK_FALSE(f.browser.context_menu().items()[0].checked);
    const std::function<void()> third = f.browser.context_menu().items()[2].action;
    f.browser.context_menu().close();
    third();
    CHECK(f.browser.active_tab() == 2);

    // At the limit the + is no longer a button, and a click on it says why.
    f.browser.open_tabs(std::vector<fs::path>(13, f.b));
    REQUIRE(f.settle());
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    draw(kWidth);
    const nordend::ui::Rect dim = bar.add_rect();
    CHECK(f.browser.cursor_at(dim.x + 5.0F, dim.y + 5.0F) != CursorShape::pointer);
    f.browser.show_message("", false);
    click(dim);
    CHECK(f.browser.tab_count() == Browser::kMaxTabs);
    CHECK(f.browser.status_bar().message() == "A window can have at most 32 tabs");
}

TEST_CASE("context menu: one taller than the window scrolls; the keys keep their item in view") {
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::views::ContextMenu menu{[] {}};
    const auto draw = [&] {
        renderer.begin_frame(400, 300, 1.0F, {});
        menu.draw(renderer, {0.0F, 0.0F, 400.0F, 300.0F}, nordend::theme::Palette{});
        renderer.end_frame();
    };
    std::optional<std::size_t> chosen;
    const auto open = [&](std::optional<std::size_t> checked) {
        std::vector<nordend::views::MenuItem> items;
        for (std::size_t i = 0; i < 32; ++i) {
            nordend::views::MenuItem item;
            item.id = item.label = std::format("{}", i);
            item.radio = checked.has_value();
            item.checked = checked == i;
            item.action = [&chosen, i] { chosen = i; };
            items.push_back(std::move(item));
        }
        chosen.reset();
        menu.open(10.0F, 10.0F, std::move(items), false);
        draw();
    };
    const auto send = [&](PointerEvent::Kind kind, float y, float wheel) {
        menu.pointer({.kind = kind, .x = 60.0F, .y = y, .wheel_y = wheel});
    };

    open(std::nullopt);
    send(PointerEvent::Kind::press, 20.0F, 0.0F);
    CHECK(chosen == 0);

    open(std::nullopt);
    send(PointerEvent::Kind::scroll, 20.0F, 100.0F);
    draw();
    send(PointerEvent::Kind::press, 280.0F, 0.0F);
    CHECK(chosen == 31);

    open(std::nullopt);
    CHECK(menu.key(key(XKB_KEY_End)));
    draw();
    send(PointerEvent::Kind::press, 280.0F, 0.0F);
    CHECK(chosen == 31);

    open(20);  // opens on the item checked
    send(PointerEvent::Kind::press, 280.0F, 0.0F);
    CHECK(chosen == 20);

    // One that fits stays as it is under the wheel, its submenu open.
    nordend::views::MenuItem parent;
    parent.id = parent.label = "parent";
    parent.submenu = true;
    parent.children.emplace_back().label = "child";
    menu.open(10.0F, 10.0F, {parent}, false);
    draw();
    send(PointerEvent::Kind::motion, 30.0F, 0.0F);
    REQUIRE(menu.submenu_open());
    draw();
    send(PointerEvent::Kind::scroll, 30.0F, 3.0F);
    CHECK(menu.submenu_open());
    CHECK(menu.highlighted() == 0);
}
