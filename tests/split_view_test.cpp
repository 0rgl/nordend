#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/state.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::test::TempDir;
using nordend::ui::CursorShape;
using nordend::ui::DropEvent;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::views::Browser;
using nordend::views::format_state;
using nordend::views::parse_state;
using nordend::views::State;
using nordend::views::StateResult;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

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

Names listing(const fs::path& directory) {
    Names names;
    std::error_code ignored;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory, ignored}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

std::unique_ptr<nordend::ui::Offscreen> offscreen(std::int32_t width, std::int32_t height) {
    try {
        return std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

struct SplitFixture {
    TempDir dir;
    fs::path left = dir.path / "alpha";
    fs::path right = dir.path / "beta";
    fs::path extra = dir.path / "gamma";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};

    SplitFixture() {
        fs::create_directories(left);
        fs::create_directories(right);
        fs::create_directories(extra);
        std::ofstream{left / "one.txt"} << "one";
        std::ofstream{right / "two.txt"} << "two";
        std::ofstream{extra / "three.txt"} << "three";
        browser.set_home_trash(dir.path / "Trash");
        browser.open(left);
        REQUIRE(settle());
    }

    bool settle() {
        return run_until(loop, [&] { return !browser.loading(); });
    }

    [[nodiscard]] fs::path active_path() {
        switch (browser.mode()) {
            case Browser::Mode::grid:
                return browser.grid().folder() ? browser.grid().folder()->path() : fs::path{};
            case Browser::Mode::details:
                return browser.details().folder() ? browser.details().folder()->path() : fs::path{};
            case Browser::Mode::columns:
                break;
        }
        return browser.columns().focused_folder() ? browser.columns().focused_folder()->path()
                                                  : fs::path{};
    }
};

}  // namespace

TEST_CASE("split view: F3 opens and closes preserving the active pane, Tab switches") {
    SplitFixture f;
    const auto now = Browser::Clock::now();
    CHECK_FALSE(f.browser.is_split());
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.browser.inactive_pane() == nullptr);

    // F3 opens the secondary pane on the same folder and focuses it.
    CHECK(f.browser.key(key(XKB_KEY_F3), now));
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    CHECK(f.browser.secondary_active());
    CHECK(f.browser.inactive_pane() != nullptr);
    CHECK(f.active_path() == f.left);
    CHECK(f.browser.tab_titles() == Names{"alpha | alpha"});

    // Navigate the active (right) pane to beta.
    f.browser.open(f.right);
    REQUIRE(f.settle());
    CHECK(f.active_path() == f.right);
    CHECK(f.browser.tab_titles() == Names{"alpha | beta"});

    // Tab switches back to the left pane (alpha) and back again.
    CHECK(f.browser.key(key(XKB_KEY_Tab), now));
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.left);

    CHECK(f.browser.key(key(XKB_KEY_Tab), now));
    CHECK(f.browser.secondary_active());
    CHECK(f.active_path() == f.right);

    // F3 closes the inactive pane and keeps the active one (beta).
    CHECK(f.browser.key(key(XKB_KEY_F3), now));
    CHECK_FALSE(f.browser.is_split());
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.right);
    CHECK(f.browser.tab_titles() == Names{"beta"});
}

TEST_CASE("split view: swap, open same, open in other pane and pick mode restriction") {
    SplitFixture f;
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"alpha | beta"});
    CHECK(f.browser.secondary_active());

    // Swap puts beta on the left and keeps focus on beta.
    f.browser.swap_panes();
    CHECK(f.browser.tab_titles() == Names{"beta | alpha"});
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.right);

    // Open same folder in the other pane copies beta to the right pane without moving focus.
    f.browser.open_same_in_other_pane();
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"beta | beta"});
    CHECK_FALSE(f.browser.secondary_active());

    // Open a specific folder in the other pane from an unsplit tab splits and opens it.
    f.browser.close_split();
    CHECK_FALSE(f.browser.is_split());
    f.browser.open_in_other_pane(f.extra);
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.browser.tab_titles() == Names{"beta | gamma"});

    // In --pick mode split view is disabled.
    f.browser.close_split();
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    f.browser.toggle_split();
    CHECK_FALSE(f.browser.is_split());
    f.browser.open_in_other_pane(f.extra);
    CHECK_FALSE(f.browser.is_split());
}

TEST_CASE("split view: state.toml round-trip, restore_tabs and Ctrl+Shift+T reopen") {
    SplitFixture f;
    f.browser.set_mode(Browser::Mode::details);
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    f.browser.set_mode(Browser::Mode::grid);
    f.browser.set_split_fraction(0.35F);
    REQUIRE(f.settle());

    // Single tab with split view is saved in state.tabs and parses back cleanly.
    const State saved = f.browser.state();
    REQUIRE(saved.tabs.size() == 1);
    REQUIRE(saved.tabs.at(0).split.has_value());
    const State::Tab::Split right_state = saved.tabs.at(0).split.value_or(State::Tab::Split{});
    CHECK(saved.tabs.at(0).folder == f.left);
    CHECK(right_state.folder == f.right);
    CHECK(right_state.mode == State::Mode::grid);
    CHECK(static_cast<double>(saved.tabs.at(0).split_fraction) == doctest::Approx(0.35));
    CHECK(saved.tabs.at(0).split_active);

    const StateResult parsed = parse_state(format_state(saved), "state.toml");
    CHECK(parsed.problems.empty());
    CHECK(parsed.state == saved);

    // Restoring into a fresh Browser reproduces both panes, modes, active side and fraction.
    Browser again{f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
    REQUIRE(again.restore_tabs(parsed.state.tabs, parsed.state.shown_tab,
                               {.folder = f.extra, .opened = {}}));
    REQUIRE(run_until(f.loop, [&] { return !again.loading(); }));
    CHECK(again.is_split());
    CHECK(again.secondary_active());
    CHECK(static_cast<double>(again.split_fraction()) == doctest::Approx(0.35));
    CHECK(again.mode() == Browser::Mode::grid);
    CHECK(again.tab_titles() == Names{"alpha | beta"});
    again.switch_pane();
    CHECK_FALSE(again.secondary_active());
    CHECK(again.mode() == Browser::Mode::details);

    // Closing a split tab and reopening it with Ctrl+Shift+T restores the split.
    again.new_tab();
    REQUIRE(run_until(f.loop, [&] { return !again.loading(); }));
    again.select_tab(0);
    again.close_tab(0);
    CHECK(again.tab_count() == 1);
    again.reopen_tab();
    REQUIRE(run_until(f.loop, [&] { return again.tab_count() == 2 && !again.loading(); }));
    CHECK(again.is_split());
    CHECK(again.tab_titles().at(0) == "alpha | beta");
    CHECK(static_cast<double>(again.split_fraction()) == doctest::Approx(0.35));
}

TEST_CASE("split view: with split_view on, new tabs open with two panes") {
    SplitFixture f;
    f.browser.split_first_tab();
    CHECK_FALSE(f.browser.is_split());  // off
    f.browser.set_split_new_tabs(true);
    CHECK_FALSE(f.browser.is_split());  // the tab open stays as it is
    f.browser.split_first_tab();
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"alpha | alpha"});
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.browser.state().tabs.empty());  // as one tab: the saved session stays

    f.browser.open(f.right);
    CHECK(f.browser.state().tabs.empty());
    f.browser.new_tab();
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"beta | alpha", "beta | beta"});
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.right);

    f.browser.open_tab(f.extra, false);
    REQUIRE(f.settle());
    CHECK(f.browser.tab_titles() == Names{"beta | alpha", "beta | beta", "gamma | gamma"});
    CHECK(f.browser.active_tab() == 1);

    // A pane closed stays closed when the session and the tab come back.
    f.browser.close_split();
    const State saved = f.browser.state();
    Browser again{f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
    again.set_split_new_tabs(true);
    REQUIRE(again.restore_tabs(saved.tabs, saved.shown_tab, {.folder = f.extra, .opened = {}}));
    REQUIRE(run_until(f.loop, [&] { return !again.loading(); }));
    CHECK(again.tab_titles() == Names{"beta | alpha", "beta", "gamma | gamma"});
    again.close_tab(1);
    again.reopen_tab();
    REQUIRE(run_until(f.loop, [&] { return again.tab_count() == 3 && !again.loading(); }));
    CHECK(again.tab_titles().at(1) == "beta");
}

TEST_CASE("split view: with split_view on, F3 makes a lone tab a session to save") {
    SplitFixture f;
    f.browser.set_split_new_tabs(true);
    f.browser.split_first_tab();
    f.browser.toggle_split();
    f.browser.toggle_split();
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    CHECK(f.browser.state().tabs.size() == 1);
}

TEST_CASE("split view: with split_view on, a session that is gone starts with two panes") {
    SplitFixture f;
    f.browser.toggle_split();
    f.browser.open(f.right);
    REQUIRE(f.settle());
    const State saved = f.browser.state();
    fs::remove_all(f.left);
    fs::remove_all(f.right);
    Browser again{f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
    again.set_split_new_tabs(true);
    bool opened = false;
    REQUIRE(again.restore_tabs(saved.tabs, saved.shown_tab,
                               {.folder = f.extra, .opened = [&opened] { opened = true; }}));
    REQUIRE(run_until(f.loop, [&] { return opened && !again.loading(); }));
    CHECK(again.tab_titles() == Names{"gamma | gamma"});
    CHECK(again.state().tabs.empty());
}

TEST_CASE("split view: with split_view on, Show in Folder splits its tabs, a chooser never") {
    SplitFixture f;
    f.browser.set_split_new_tabs(true);
    f.browser.show_items({f.right / "two.txt"}, false);
    REQUIRE(run_until(f.loop, [&] { return f.browser.tab_titles() == Names{"beta"}; }));
    f.browser.show_items({f.right / "two.txt", f.extra / "three.txt"}, false, true);
    REQUIRE(run_until(f.loop, [&] { return f.browser.tab_count() == 2 && !f.browser.loading(); }));
    CHECK(f.browser.tab_titles() == Names{"beta | beta", "gamma | gamma"});
    CHECK(f.active_path() == f.right);

    Browser chooser{f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
    chooser.set_split_new_tabs(true);
    chooser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    chooser.open(f.left);
    chooser.split_first_tab();
    CHECK_FALSE(chooser.is_split());
}

TEST_CASE("split view: invalid split fields in state.toml leave out only the split") {
    const StateResult bad = parse_state(R"([[tab]]
folder = "/tmp"
mode = "details"
split_folder = "relative/path"
)",
                                        "state.toml");
    REQUIRE(bad.state.tabs.size() == 1);
    CHECK_FALSE(bad.state.tabs.at(0).split.has_value());
    CHECK_FALSE(bad.problems.empty());

    const StateResult nan_frac = parse_state(R"([[tab]]
folder = "/tmp"
mode = "details"
split_folder = "/var"
split_fraction = nan
split_active = true
)",
                                             "state.toml");
    REQUIRE(nan_frac.state.tabs.size() == 1);
    CHECK_FALSE(nan_frac.state.tabs.at(0).split.has_value());
    CHECK(static_cast<double>(nan_frac.state.tabs.at(0).split_fraction) == doctest::Approx(0.5));
    CHECK_FALSE(nan_frac.state.tabs.at(0).split_active);
    CHECK_FALSE(nan_frac.problems.empty());

    const StateResult high_frac = parse_state(R"([[tab]]
folder = "/tmp"
mode = "details"
split_folder = "/var"
split_fraction = 0.9
)",
                                              "state.toml");
    REQUIRE(high_frac.state.tabs.size() == 1);
    CHECK_FALSE(high_frac.state.tabs.at(0).split.has_value());
    CHECK_FALSE(high_frac.problems.empty());

    const StateResult bad_active = parse_state(R"([[tab]]
folder = "/tmp"
mode = "details"
split_folder = "/var"
split_active = "yes"
)",
                                               "state.toml");
    REQUIRE(bad_active.state.tabs.size() == 1);
    CHECK_FALSE(bad_active.state.tabs.at(0).split.has_value());
    CHECK_FALSE(bad_active.problems.empty());

    State with_nan;
    State::Tab nan_tab;
    nan_tab.folder = "/tmp";
    nan_tab.split = State::Tab::Split{
        .folder = "/var",
        .mode = State::Mode::columns,
        .root = {},
        .cursor = {},
    };
    nan_tab.split_fraction = std::numeric_limits<float>::quiet_NaN();
    with_nan.tabs.push_back(std::move(nan_tab));
    const StateResult formatted = parse_state(format_state(with_nan), "state.toml");
    CHECK(formatted.problems.empty());
    REQUIRE(formatted.state.tabs.size() == 1);
    REQUIRE(formatted.state.tabs.at(0).split.has_value());
    CHECK(static_cast<double>(formatted.state.tabs.at(0).split_fraction) == doctest::Approx(0.5));

    // Boundary fractions 0.2F and 0.8F round-trip cleanly through format_state() / parse_state().
    for (const float edge : {Browser::kMinSplitFraction, Browser::kMaxSplitFraction}) {
        State boundary;
        State::Tab tab;
        tab.folder = "/tmp";
        tab.split = State::Tab::Split{
            .folder = "/var",
            .mode = State::Mode::details,
            .root = {},
            .cursor = {},
        };
        tab.split_fraction = edge;
        boundary.tabs.push_back(std::move(tab));
        const std::string text = format_state(boundary);
        if (edge == Browser::kMinSplitFraction) {
            CHECK(text.find("split_fraction = 0.2\n") != std::string::npos);
        }
        const StateResult round_trip = parse_state(text, "state.toml");
        CHECK(round_trip.problems.empty());
        REQUIRE(round_trip.state.tabs.size() == 1);
        REQUIRE(round_trip.state.tabs.at(0).split.has_value());
        CHECK(round_trip.state.tabs.at(0).split_fraction == edge);
    }

    // Values just below 0.2 or outside float range stay rejected without UB.
    for (const std::string_view bad_value : {"0.19", "1e300"}) {
        const StateResult rejected = parse_state(std::format(R"([[tab]]
folder = "/tmp"
mode = "details"
split_folder = "/var"
split_fraction = {}
)",
                                                             bad_value),
                                                 "state.toml");
        REQUIRE(rejected.state.tabs.size() == 1);
        CHECK_FALSE(rejected.state.tabs.at(0).split.has_value());
        CHECK_FALSE(rejected.problems.empty());
    }
}

TEST_CASE("split view: saving state keeps the non-trash pane of a split tab") {
    SplitFixture f;
    // Unsplit trash tab is still omitted from state.toml.
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    CHECK(f.browser.state().tabs.empty());

    // Split tab with Trash on the left and a real folder on the right keeps the right pane.
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    const State left_trash = f.browser.state();
    REQUIRE(left_trash.tabs.size() == 1);
    CHECK(left_trash.tabs.at(0).folder == f.right);
    CHECK_FALSE(left_trash.tabs.at(0).split.has_value());

    // Split tab with a real folder on the left and Trash on the right keeps the left pane.
    f.browser.switch_pane();
    f.browser.open(f.left);
    REQUIRE(f.settle());
    f.browser.switch_pane();
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    const State right_trash = f.browser.state();
    REQUIRE(right_trash.tabs.size() == 1);
    CHECK(right_trash.tabs.at(0).folder == f.left);
    CHECK_FALSE(right_trash.tabs.at(0).split.has_value());
}

TEST_CASE(
    "split view: F3 releases sidebar focus, Tab without split is ignored, and Quick Look closes "
    "symmetrically") {
    SplitFixture f;
    const auto now = Browser::Clock::now();

    // Without split view, Tab is not swallowed.
    CHECK_FALSE(f.browser.is_split());
    CHECK_FALSE(f.browser.key(key(XKB_KEY_Tab), now));

    // Place the cursor on one.txt so Quick Look has an entry to preview.
    CHECK(f.browser.key(key(XKB_KEY_Down), now));

    // Even while Quick Look is open without split view, Tab is not swallowed.
    CHECK(f.browser.key(key(XKB_KEY_space), now));
    REQUIRE(f.browser.quick_look().is_open());
    CHECK_FALSE(f.browser.key(key(XKB_KEY_Tab), now));
    CHECK(f.browser.quick_look().is_open());
    CHECK(f.browser.key(key(XKB_KEY_space), now));
    CHECK_FALSE(f.browser.quick_look().is_open());

    // F3 while the sidebar has focus opens split view and returns keyboard focus to the view.
    f.browser.set_sidebar_visible(true);
    f.browser.sidebar().set_focused(true);
    REQUIRE(f.browser.sidebar().focused());
    CHECK(f.browser.key(key(XKB_KEY_F3), now));
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    CHECK_FALSE(f.browser.sidebar().focused());
    CHECK(f.browser.secondary_active());
    // Select one.txt in the newly opened secondary pane too.
    CHECK(f.browser.key(key(XKB_KEY_Down), now));
    // Tab now switches panes right away.
    CHECK(f.browser.key(key(XKB_KEY_Tab), now));
    CHECK_FALSE(f.browser.secondary_active());

    // Quick Look closes symmetrically on Tab switch and on F3 close_split.
    CHECK(f.browser.key(key(XKB_KEY_space), now));
    REQUIRE(f.browser.quick_look().is_open());
    CHECK(f.browser.key(key(XKB_KEY_Tab), now));
    CHECK_FALSE(f.browser.quick_look().is_open());
    CHECK(f.browser.secondary_active());

    CHECK(f.browser.key(key(XKB_KEY_space), now));
    REQUIRE(f.browser.quick_look().is_open());
    CHECK(f.browser.key(key(XKB_KEY_F3), now));
    CHECK_FALSE(f.browser.is_split());
    CHECK_FALSE(f.browser.quick_look().is_open());
}

TEST_CASE("split view: missing restored split pane closes cleanly and leaves its pane") {
    SplitFixture f;
    const fs::path gone = f.dir.path / "gone";
    const auto now = Browser::Clock::now();

    // Missing secondary pane while secondary was active.
    {
        Browser restored{
            f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
        State::Tab tab;
        tab.folder = f.left;
        tab.mode = State::Mode::details;
        tab.split = State::Tab::Split{
            .folder = gone,
            .mode = State::Mode::details,
            .root = {},
            .cursor = {},
        };
        tab.split_active = true;
        REQUIRE(restored.restore_tabs({tab}, 0, {.folder = f.extra, .opened = {}}));
        CHECK(restored.key(key(XKB_KEY_Menu), now));
        REQUIRE(restored.context_menu().is_open());
        REQUIRE(run_until(f.loop, [&] { return !restored.loading(); }));
        CHECK_FALSE(restored.is_split());
        CHECK_FALSE(restored.context_menu().is_open());
        REQUIRE(restored.details().folder() != nullptr);
        CHECK(restored.details().folder()->path() == f.left);
    }

    // Missing primary pane while primary was active promotes secondary and leaves the dropped pane.
    {
        Browser restored{
            f.loop, f.pool, f.watcher, MimeDatabase::load(), [] {}, [](CursorShape) {}};
        State::Tab tab;
        tab.folder = gone;
        tab.mode = State::Mode::details;
        tab.split = State::Tab::Split{
            .folder = f.right,
            .mode = State::Mode::details,
            .root = {},
            .cursor = {},
        };
        tab.split_active = false;
        REQUIRE(restored.restore_tabs({tab}, 0, {.folder = f.extra, .opened = {}}));
        CHECK(restored.key(key(XKB_KEY_Menu), now));
        REQUIRE(restored.context_menu().is_open());
        REQUIRE(run_until(f.loop, [&] { return !restored.loading(); }));
        CHECK_FALSE(restored.is_split());
        CHECK_FALSE(restored.context_menu().is_open());
        REQUIRE(restored.details().folder() != nullptr);
        CHECK(restored.details().folder()->path() == f.right);
    }
}

TEST_CASE("split view: reopen_tab drops a secondary pane whose folder was removed") {
    SplitFixture f;
    f.browser.set_mode(Browser::Mode::details);
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    f.browser.new_tab();
    REQUIRE(f.settle());
    f.browser.select_tab(0);
    f.browser.close_tab(0);
    REQUIRE(f.browser.tab_count() == 1);

    fs::remove_all(f.right);
    f.browser.reopen_tab();
    REQUIRE(run_until(f.loop, [&] { return f.browser.tab_count() == 2 && !f.browser.loading(); }));
    CHECK_FALSE(f.browser.is_split());
    CHECK(f.active_path() == f.left);
}

TEST_CASE(
    "split view: click and divider drag, double-click reset, and drag-and-drop between panes") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 640;
    auto gl = offscreen(width, height);
    if (!gl) {
        return;
    }
    SplitFixture f;
    f.browser.set_sidebar_visible(false);
    f.browser.set_info_visible(false);
    f.browser.set_mode(Browser::Mode::details);
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());

    // Wire a minimal fake DragAndDrop to test cross-pane drop.
    bool drag_started = false;
    bool drop_finished = false;
    f.browser.set_drag_and_drop({
        .start =
            [&](const std::vector<nordend::views::DragAndDrop::Format>&) { drag_started = true; },
        .cancel = [] {},
        .types = [] { return std::vector<std::string>{"text/uri-list"}; },
        .source_actions = [] { return nordend::ui::kDndCopy | nordend::ui::kDndMove; },
        .action = [] { return nordend::ui::kDndMove; },
        .accept = [](const std::optional<std::string>&, std::uint32_t, std::uint32_t) {},
        .read = [](std::uint64_t, const std::string&, const nordend::views::DragAndDrop::Done&) {},
        .receive = [](std::uint64_t, const std::string&) { return -1; },
        .finish = [&](std::uint64_t, bool) { drop_finished = true; },
        .modifiers = [] { return Modifiers{}; },
    });

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const nordend::theme::Palette palette;
    const nordend::ui::Rect bounds{
        0.0F,
        0.0F,
        static_cast<float>(width),
        static_cast<float>(height),
    };
    const auto draw = [&](Browser::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, palette.surface);
        f.browser.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
    };
    const auto now = Browser::Clock::now();
    draw(now);

    // Secondary (right) pane is active. Clicking inside the left pane activates it.
    REQUIRE(f.browser.secondary_active());
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = 120.0F,
            .y = 140.0F,
            .button = PointerButton::left,
            .click_count = 1,
        },
        now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::release,
            .x = 120.0F,
            .y = 140.0F,
            .button = PointerButton::left,
        },
        now);
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.left);

    // Hovering the divider reports ew_resize; dragging changes split_fraction; double-click resets.
    const float divider_x = 500.0F;
    CHECK(f.browser.cursor_at(divider_x, 200.0F) == CursorShape::ew_resize);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = divider_x,
            .y = 200.0F,
            .button = PointerButton::left,
            .click_count = 1,
        },
        now);
    f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 300.0F, .y = 200.0F}, now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::release,
            .x = 300.0F,
            .y = 200.0F,
            .button = PointerButton::left,
        },
        now);
    CHECK(static_cast<double>(f.browser.split_fraction()) == doctest::Approx(0.3));
    draw(now);

    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = 300.0F,
            .y = 200.0F,
            .button = PointerButton::left,
            .click_count = 2,
        },
        now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::release,
            .x = 300.0F,
            .y = 200.0F,
            .button = PointerButton::left,
        },
        now);
    CHECK(static_cast<double>(f.browser.split_fraction()) == doctest::Approx(0.5));
    draw(now);

    // Drag one.txt from the left pane and drop it onto the right pane (beta).
    float first_row_y = -1.0F;
    for (int y = 40; y < 200; y += 4) {
        const auto fy = static_cast<float>(y);
        if (const auto hit = f.browser.details().hit(28.0F, fy); hit && hit->on_item) {
            first_row_y = fy;
            break;
        }
    }
    REQUIRE(first_row_y > 0.0F);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = 28.0F,
            .y = first_row_y,
            .button = PointerButton::left,
            .click_count = 1,
        },
        now);
    f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 48.0F, .y = first_row_y}, now);
    REQUIRE(drag_started);
    f.browser.drop_event({.kind = DropEvent::Kind::motion, .x = 750.0F, .y = 200.0F});
    f.browser.drop_event({.kind = DropEvent::Kind::drop, .x = 750.0F, .y = 200.0F, .drop = 1});
    f.browser.drag_ended();
    CHECK(drop_finished);
    REQUIRE(
        run_until(f.loop, [&] { return !f.browser.loading() && fs::exists(f.right / "one.txt"); }));
    CHECK(listing(f.left).empty());
    CHECK(listing(f.right) == Names{"one.txt", "two.txt"});
    // Arriving file is selected in the inactive destination pane too.
    REQUIRE(run_until(f.loop, [&] {
        const auto* other = f.browser.inactive_pane();
        return other != nullptr && other->details.folder() != nullptr &&
               other->details.folder()->selected_names() == Names{"one.txt"};
    }));

    // Switching tabs mid-divider-drag must cancel the drag so the new tab's split stays intact.
    draw(now);
    f.browser.new_tab();
    REQUIRE(f.settle());
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.select_tab(0);
    draw(now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = 500.0F,
            .y = 200.0F,
            .button = PointerButton::left,
            .click_count = 1,
        },
        now);
    f.browser.select_tab(1);
    draw(now);
    f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 260.0F, .y = 200.0F}, now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::release,
            .x = 260.0F,
            .y = 200.0F,
            .button = PointerButton::left,
        },
        now);
    CHECK(static_cast<double>(f.browser.split_fraction()) == doctest::Approx(0.5));
    f.browser.select_tab(0);
    CHECK(static_cast<double>(f.browser.split_fraction()) == doctest::Approx(0.5));

    // Narrowing the window below the info pane threshold cancels an in-progress info-edge drag.
    f.browser.set_info_visible(true);
    draw(now);
    const float info_before = f.browser.info_pane().width();
    const float info_edge = static_cast<float>(width) - info_before;
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::press,
            .x = info_edge,
            .y = 200.0F,
            .button = PointerButton::left,
            .click_count = 1,
        },
        now);
    const nordend::ui::Rect narrow{0.0F, 0.0F, 500.0F, static_cast<float>(height)};
    renderer.begin_frame(width, height, 1.0F, palette.surface);
    f.browser.draw(renderer, narrow, palette, icons, now);
    renderer.end_frame();
    f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 400.0F, .y = 200.0F}, now);
    f.browser.pointer(
        {
            .kind = PointerEvent::Kind::release,
            .x = 400.0F,
            .y = 200.0F,
            .button = PointerButton::left,
        },
        now);
    CHECK(static_cast<double>(f.browser.info_pane().width()) ==
          doctest::Approx(static_cast<double>(info_before)));

    // DnD hover at the top edge of the shared info pane must not trigger pane auto-scroll.
    for (int i = 0; i < 40; ++i) {
        std::ofstream{f.left / ("item_" + std::to_string(i) + ".txt")} << "x\n";
    }
    REQUIRE(run_until(f.loop, [&] {
        return f.browser.details().folder() != nullptr &&
               f.browser.details().folder()->entries().size() == 40;
    }));
    draw(now);
    CHECK(f.browser.key(key(XKB_KEY_End), now));
    // End starts a smooth glide in DetailsView; advance past it before checking DnD auto-scroll.
    draw(now);
    draw(now + 2s);
    REQUIRE_FALSE(f.browser.animating());
    f.browser.drop_event({.kind = DropEvent::Kind::motion, .x = 850.0F, .y = 45.0F});
    const auto wait_timer = f.loop.add_timer(100ms, 0ms, [&] { f.loop.quit(0); });
    f.loop.run();
    f.loop.remove(wait_timer);
    CHECK_FALSE(f.browser.animating());
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
}

TEST_CASE("split view: status bar button toggles split, hides in --pick, and shows tooltips") {
    const auto gl = offscreen(1000, 640);
    if (!gl) {
        return;
    }
    SplitFixture f;
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const nordend::theme::Palette palette;
    const nordend::ui::Rect bounds{0.0F, 0.0F, 1000.0F, 640.0F};
    const auto now = Browser::Clock::now();
    const auto draw = [&] {
        renderer.begin_frame(1000, 640, 1.0F, palette.surface);
        f.browser.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
    };
    const auto center_of = [](const nordend::ui::Rect& rect) {
        return std::pair{rect.x + (rect.width / 2.0F), rect.y + (rect.height / 2.0F)};
    };
    const auto hover = [&](const nordend::ui::Rect& rect) {
        const auto [x, y] = center_of(rect);
        f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = x, .y = y}, now);
    };
    const auto click = [&](const nordend::ui::Rect& rect) {
        const auto [x, y] = center_of(rect);
        f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = x, .y = y}, now);
        f.browser.pointer({.kind = PointerEvent::Kind::press,
                           .x = x,
                           .y = y,
                           .button = PointerButton::left,
                           .click_count = 1},
                          now);
        f.browser.pointer(
            {.kind = PointerEvent::Kind::release, .x = x, .y = y, .button = PointerButton::left},
            now);
    };

    draw();
    const auto& bar = f.browser.status_bar();
    REQUIRE_FALSE(bar.tooltip_visible());
    REQUIRE_FALSE(bar.tooltip_pending());

    const nordend::ui::Rect split_rect = bar.button_bounds(nordend::views::StatusBar::kSplitButton);
    REQUIRE_FALSE(split_rect.empty());
    CHECK(bar.clickable_at(split_rect.x + 4.0F, split_rect.y + 4.0F));

    // Clicking the split button toggles split view just like F3.
    CHECK_FALSE(f.browser.is_split());
    click(split_rect);
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    draw();

    // Hovering a button arms a one-shot timer; moving across all 5 buttons updates the tooltip.
    hover(bar.button_bounds(0));
    CHECK(bar.tooltip_pending());
    CHECK_FALSE(bar.tooltip_visible());
    REQUIRE(run_until(f.loop, [&] { return bar.tooltip_visible(); }));
    CHECK_FALSE(bar.tooltip_pending());
    CHECK(bar.tooltip_text() == "Columns  Ctrl+1");
    draw();

    hover(bar.button_bounds(1));
    CHECK(bar.tooltip_text() == "Grid  Ctrl+2");
    hover(bar.button_bounds(2));
    CHECK(bar.tooltip_text() == "Details  Ctrl+3");
    hover(bar.button_bounds(nordend::views::StatusBar::kSplitButton));
    CHECK(bar.tooltip_text() == "Close Split View  F3");
    hover(bar.button_bounds(nordend::views::StatusBar::kHelpButton));
    CHECK(bar.tooltip_text() == "Keyboard Shortcuts  F1  ?");
    draw();

    // Leaving cancels and hides the tooltip (no timers left running in idle).
    f.browser.pointer({.kind = PointerEvent::Kind::leave}, now);
    CHECK_FALSE(bar.tooltip_visible());
    CHECK_FALSE(bar.tooltip_pending());

    // Clicking the split button again closes split view and updates the tooltip label.
    click(bar.button_bounds(nordend::views::StatusBar::kSplitButton));
    CHECK_FALSE(f.browser.is_split());
    CHECK_FALSE(bar.tooltip_visible());
    CHECK_FALSE(bar.tooltip_pending());
    draw();

    f.browser.pointer({.kind = PointerEvent::Kind::leave}, now);
    hover(bar.button_bounds(nordend::views::StatusBar::kSplitButton));
    REQUIRE(run_until(f.loop, [&] { return bar.tooltip_visible(); }));
    CHECK(bar.tooltip_text() == "Split View  F3");

    // Pressing a key hides the tooltip without leaving a timer behind.
    f.browser.key(key(XKB_KEY_Down), now);
    CHECK_FALSE(bar.tooltip_visible());
    CHECK_FALSE(bar.tooltip_pending());

    // Opening shortcuts via "?" clears status bar hover on overlay events and lets tooltips work
    // again once closed.
    click(bar.button_bounds(nordend::views::StatusBar::kHelpButton));
    REQUIRE(f.browser.shortcuts_overlay().is_open());
    draw();
    CHECK_FALSE(bar.tooltip_visible());
    CHECK_FALSE(bar.tooltip_pending());
    f.browser.key(key(XKB_KEY_Escape), now);
    REQUIRE_FALSE(f.browser.shortcuts_overlay().is_open());
    hover(bar.button_bounds(nordend::views::StatusBar::kHelpButton));
    REQUIRE(run_until(f.loop, [&] { return bar.tooltip_visible(); }));
    CHECK(bar.tooltip_text() == "Keyboard Shortcuts  F1  ?");

    // Narrow window with a visible tooltip renders without overflow.
    renderer.begin_frame(1000, 640, 1.0F, palette.surface);
    f.browser.draw(renderer, {0.0F, 0.0F, 160.0F, 640.0F}, palette, icons, now);
    renderer.end_frame();
    draw();

    // Closing split view from the status bar button while the right pane is active keeps the
    // right pane (matching F3).
    click(bar.button_bounds(nordend::views::StatusBar::kSplitButton));
    REQUIRE(f.settle());
    REQUIRE(f.browser.is_split());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    REQUIRE(f.active_path() == f.right);
    draw();
    click(bar.button_bounds(nordend::views::StatusBar::kSplitButton));
    CHECK_FALSE(f.browser.is_split());
    CHECK(f.active_path() == f.right);

    // Active transfer controls stay to the left of the view/split buttons without overlapping.
    f.browser.status_bar().set_transfer(
        nordend::views::TransferStatus{.text = "Copying 5 items", .fraction = 0.5F});
    draw();
    const nordend::ui::Rect cols_rect = bar.button_bounds(0);
    const nordend::ui::Rect split_during_transfer =
        bar.button_bounds(nordend::views::StatusBar::kSplitButton);
    CHECK(split_during_transfer.x >= cols_rect.right());
    click(split_during_transfer);
    REQUIRE(f.settle());
    CHECK(f.browser.is_split());
    f.browser.status_bar().set_transfer(std::nullopt);

    // In --pick mode, the split button is hidden and any tooltip is dismissed.
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    draw();
    CHECK(bar.button_bounds(nordend::views::StatusBar::kSplitButton).empty());
    CHECK_FALSE(bar.button_bounds(0).empty());
    CHECK_FALSE(bar.button_bounds(nordend::views::StatusBar::kHelpButton).empty());
}

TEST_CASE("split view: copy and move to other pane in both directions, undo, and sidecars") {
    SplitFixture f;
    f.browser.set_mode(Browser::Mode::details);
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    f.browser.switch_pane();
    REQUIRE_FALSE(f.browser.secondary_active());
    REQUIRE(f.active_path() == f.left);

    const auto now = Browser::Clock::now();
    const auto active_folder = [&f] { return f.browser.details().folder(); };
    const auto select_name = [&](const std::string& name) {
        const auto folder = active_folder();
        REQUIRE(folder != nullptr);
        folder->set_cursor(std::nullopt);
        const auto& entries = folder->entries();
        const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        folder->set_cursor(static_cast<std::size_t>(it - entries.begin()));
    };
    const auto choose_menu = [&](const std::string& id) {
        CHECK(f.browser.key(key(XKB_KEY_Menu), now));
        REQUIRE(f.browser.context_menu().is_open());
        const auto& items = f.browser.context_menu().items();
        for (std::size_t i = 0; i <= items.size(); ++i) {
            const std::optional<std::size_t> at = f.browser.context_menu().highlighted();
            if (at && items[*at].id == id) {
                CHECK(f.browser.key(key(XKB_KEY_Return), now));
                return;
            }
            f.browser.key(key(XKB_KEY_Down), now);
        }
        FAIL("no menu item " << id);
    };
    const auto run_palette = [&](const std::string& id) {
        const auto items = f.browser.palette_items();
        const auto it = std::ranges::find(items, id, &nordend::views::PaletteItem::id);
        REQUIRE(it != items.end());
        CHECK(it->keys.empty());
        it->action();
    };

    // Left -> right copy via context menu, then undo.
    select_name("one.txt");
    choose_menu("copy_other_pane");
    REQUIRE(
        run_until(f.loop, [&] { return !f.browser.loading() && fs::exists(f.right / "one.txt"); }));
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(f.active_path() == f.left);
    CHECK(listing(f.left) == Names{"one.txt"});
    CHECK(listing(f.right) == Names{"one.txt", "two.txt"});
    REQUIRE(run_until(f.loop, [&] {
        const auto* other = f.browser.inactive_pane();
        return other != nullptr && other->details.folder() != nullptr &&
               other->details.folder()->selected_names() == Names{"one.txt"};
    }));

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), now));
    REQUIRE(run_until(f.loop,
                      [&] { return !f.browser.loading() && !fs::exists(f.right / "one.txt"); }));
    CHECK(listing(f.left) == Names{"one.txt"});
    CHECK(listing(f.right) == Names{"two.txt"});

    // Left -> right move via command palette, then undo.
    select_name("one.txt");
    run_palette("command:move_other_pane");
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.right / "one.txt") &&
               !fs::exists(f.left / "one.txt");
    }));
    CHECK_FALSE(f.browser.secondary_active());
    CHECK(listing(f.left).empty());
    CHECK(listing(f.right) == Names{"one.txt", "two.txt"});

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), now));
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.left / "one.txt") &&
               !fs::exists(f.right / "one.txt");
    }));
    CHECK(listing(f.left) == Names{"one.txt"});
    CHECK(listing(f.right) == Names{"two.txt"});

    // Right -> left copy and move keep the right pane active.
    f.browser.switch_pane();
    REQUIRE(f.browser.secondary_active());
    REQUIRE(f.active_path() == f.right);
    select_name("two.txt");
    run_palette("command:copy_other_pane");
    REQUIRE(
        run_until(f.loop, [&] { return !f.browser.loading() && fs::exists(f.left / "two.txt"); }));
    CHECK(f.browser.secondary_active());
    CHECK(listing(f.left) == Names{"one.txt", "two.txt"});
    CHECK(listing(f.right) == Names{"two.txt"});

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), now));
    REQUIRE(
        run_until(f.loop, [&] { return !f.browser.loading() && !fs::exists(f.left / "two.txt"); }));

    select_name("two.txt");
    choose_menu("move_other_pane");
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.left / "two.txt") &&
               !fs::exists(f.right / "two.txt");
    }));
    CHECK(f.browser.secondary_active());
    CHECK(listing(f.left) == Names{"one.txt", "two.txt"});
    CHECK(listing(f.right).empty());
    REQUIRE(run_until(f.loop, [&] {
        const auto* other = f.browser.inactive_pane();
        return other != nullptr && other->details.folder() != nullptr &&
               other->details.folder()->selected_names() == Names{"two.txt"};
    }));

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), now));
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.right / "two.txt") &&
               !fs::exists(f.left / "two.txt");
    }));

    // Sidecar file follows its RAW file and undoes with it.
    std::ofstream{f.left / "P1.ORF"} << "raw";
    std::ofstream{f.left / "P1.ORF.xmp"} << "xmp";
    f.browser.switch_pane();
    REQUIRE_FALSE(f.browser.secondary_active());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = active_folder()->entries();
        return std::ranges::find(entries, "P1.ORF", &nordend::fs::Entry::name) != entries.end() &&
               std::ranges::find(entries, "P1.ORF.xmp", &nordend::fs::Entry::name) != entries.end();
    }));
    select_name("P1.ORF");
    choose_menu("move_other_pane");
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.right / "P1.ORF") &&
               fs::exists(f.right / "P1.ORF.xmp") && !fs::exists(f.left / "P1.ORF") &&
               !fs::exists(f.left / "P1.ORF.xmp");
    }));
    CHECK_FALSE(f.browser.secondary_active());

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), now));
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.left / "P1.ORF") &&
               fs::exists(f.left / "P1.ORF.xmp") && !fs::exists(f.right / "P1.ORF") &&
               !fs::exists(f.right / "P1.ORF.xmp");
    }));
}

TEST_CASE(
    "split view: other pane target uses focused column, menu open snapshot, archive, and search") {
    SplitFixture f;
    const auto now = Browser::Clock::now();
    const auto choose_menu = [&](const std::string& id) {
        const auto& items = f.browser.context_menu().items();
        for (std::size_t i = 0; i <= items.size(); ++i) {
            const std::optional<std::size_t> at = f.browser.context_menu().highlighted();
            if (at && items[*at].id == id) {
                CHECK(f.browser.key(key(XKB_KEY_Return), now));
                return;
            }
            f.browser.key(key(XKB_KEY_Down), now);
        }
        FAIL("no menu item " << id);
    };

    // Column view: destination is the focused column of the other pane, not its root column.
    fs::create_directories(f.right / "sub");
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.open(f.right);
    REQUIRE(f.settle());
    REQUIRE(f.browser.columns().focused_folder() != nullptr);
    {
        const auto& entries = f.browser.columns().focused_folder()->entries();
        const auto it = std::ranges::find(entries, "sub", &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        f.browser.columns().focused_folder()->set_cursor(
            static_cast<std::size_t>(it - entries.begin()));
    }
    CHECK(f.browser.key(key(XKB_KEY_Right), now));
    REQUIRE(f.settle());
    REQUIRE(f.browser.columns().column_count() == 2);
    REQUIRE(f.browser.columns().focused_folder()->path() == f.right / "sub");

    f.browser.switch_pane();
    REQUIRE_FALSE(f.browser.secondary_active());
    f.browser.columns().focused_folder()->set_cursor(0);
    CHECK(f.browser.key(key(XKB_KEY_Menu), now));
    REQUIRE(f.browser.context_menu().is_open());
    choose_menu("copy_other_pane");
    REQUIRE(run_until(
        f.loop, [&] { return !f.browser.loading() && fs::exists(f.right / "sub" / "one.txt"); }));
    CHECK_FALSE(fs::exists(f.right / "one.txt"));
    CHECK_FALSE(f.browser.secondary_active());

    // Changing the other pane while the menu is open keeps the destination from when it opened.
    f.browser.set_mode(Browser::Mode::details);
    f.browser.open_in_other_pane(f.right);
    REQUIRE(f.settle());
    std::ofstream{f.left / "snap.txt"} << "snap";
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, "snap.txt", &nordend::fs::Entry::name) != entries.end();
    }));
    {
        const auto& entries = f.browser.details().folder()->entries();
        const auto it = std::ranges::find(entries, "snap.txt", &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        f.browser.details().folder()->set_cursor(static_cast<std::size_t>(it - entries.begin()));
    }
    CHECK(f.browser.key(key(XKB_KEY_Menu), now));
    REQUIRE(f.browser.context_menu().is_open());
    f.browser.open_in_other_pane(f.extra);
    REQUIRE(f.settle());
    REQUIRE(f.browser.context_menu().is_open());
    choose_menu("copy_other_pane");
    REQUIRE(run_until(f.loop,
                      [&] { return !f.browser.loading() && fs::exists(f.right / "snap.txt"); }));
    CHECK_FALSE(fs::exists(f.extra / "snap.txt"));

    // Archive as source extracts to the other pane; Move is not offered.
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.dir.path / "basic.zip");
    f.browser.open(f.dir.path / "basic.zip");
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        return f.browser.details().folder() && !f.browser.details().folder()->entries().empty();
    }));
    {
        const auto& entries = f.browser.details().folder()->entries();
        const auto it = std::ranges::find(entries, "a.txt", &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        f.browser.details().folder()->set_cursor(static_cast<std::size_t>(it - entries.begin()));
    }
    CHECK(f.browser.key(key(XKB_KEY_Menu), now));
    REQUIRE(f.browser.context_menu().is_open());
    CHECK(std::ranges::any_of(f.browser.context_menu().items(),
                              [](const auto& item) { return item.id == "copy_other_pane"; }));
    CHECK(std::ranges::none_of(f.browser.context_menu().items(),
                               [](const auto& item) { return item.id == "move_other_pane"; }));
    choose_menu("copy_other_pane");
    REQUIRE(
        run_until(f.loop, [&] { return !f.browser.loading() && fs::exists(f.extra / "a.txt"); }));

    // Search results as source pass their base folder so nested matches move cleanly.
    fs::create_directories(f.left / "nested");
    std::ofstream{f.left / "nested" / "deep.txt"} << "deep";
    f.browser.open(nordend::fs::search_path(f.left, "deep"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.details().folder()->entries();
        return std::ranges::find(entries, "nested/deep.txt", &nordend::fs::Entry::name) !=
               entries.end();
    }));
    {
        const auto& entries = f.browser.details().folder()->entries();
        const auto it = std::ranges::find(entries, "nested/deep.txt", &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        f.browser.details().folder()->set_cursor(static_cast<std::size_t>(it - entries.begin()));
    }
    CHECK(f.browser.key(key(XKB_KEY_Menu), now));
    REQUIRE(f.browser.context_menu().is_open());
    choose_menu("move_other_pane");
    REQUIRE(run_until(f.loop, [&] {
        return !f.browser.loading() && fs::exists(f.extra / "deep.txt") &&
               !fs::exists(f.left / "nested" / "deep.txt");
    }));
}
