#include "nordend/views/state.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::fs::SortKey;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::format_state;
using nordend::views::load_state;
using nordend::views::merged_state;
using nordend::views::parse_state;
using nordend::views::State;
using nordend::views::StateKeeper;
using nordend::views::StateResult;
using namespace std::chrono_literals;

namespace {

StateResult parse(std::string_view text) { return parse_state(text, "state.toml"); }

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

// Every value away from its default.
State changed() {
    State s;
    s.mode = State::Mode::details;
    s.show_hidden = true;
    s.sidebar_visible = false;
    s.sidebar_width = 260.5F;
    s.info_visible = false;
    s.info_width = 410.0F;
    s.info_expanded = true;
    s.sort_key = SortKey::modified;
    s.sort_descending = true;
    s.details_widths = {80.0F, 170.0F, 240.0F};
    s.list_size = 3;
    s.grid_icon = 192;
    s.window_width = 1400;
    s.window_height = 900;
    s.maximized = true;
    s.folder_views = State::FolderViews{{{.folder = "/home/a/Pictures",
                                          .mode = State::Mode::grid,
                                          .sort_key = SortKey::modified,
                                          .sort_descending = true},
                                         {.folder = "/srv/code",
                                          .mode = State::Mode::details,
                                          .sort_key = SortKey::name,
                                          .sort_descending = false}}};
    s.sidebar_menu = {.places_order = {"music", "home"},
                      .places_hidden = {"desktop"},
                      .drives_order = {"AAAA-1111"},
                      .drives_hidden = {"/mnt/backup"}};
    return s;
}

}  // namespace

TEST_CASE("state: written and read back the same") {
    const StateResult result = parse(format_state(changed()));
    CHECK(result.problems.empty());
    CHECK(result.state == changed());

    const StateResult defaults = parse(format_state(State{}));
    CHECK(defaults.problems.empty());
    CHECK(defaults.state == State{});
}

TEST_CASE("state: empty or missing is the defaults, quietly") {
    CHECK(parse("").state == State{});
    CHECK(parse("").problems.empty());
    const TempDir dir;
    const StateResult missing = load_state(dir.path / "none" / "state.toml");
    CHECK(missing.state == State{});
    CHECK(missing.problems.empty());
}

TEST_CASE("state: bad values keep their default, each reported where it is") {
    const StateResult result = parse(R"([view]
mode = "tree"
show_hidden = "yes"

[sidebar]
width = 5

[window]
width = 100000
height = 700
)");
    CHECK(result.state.mode == State::Mode::columns);
    CHECK_FALSE(result.state.show_hidden);
    CHECK(result.state.sidebar_width == State{}.sidebar_width);
    CHECK(result.state.window_width == State{}.window_width);
    CHECK(result.state.window_height == 700);  // the good one is taken
    REQUIRE(result.problems.size() == 4);
    CHECK(result.problems[0].starts_with("state.toml:2:"));
    CHECK(result.problems[0].find("view.mode") != std::string::npos);
    CHECK(result.problems[1].starts_with("state.toml:3:"));
    CHECK(result.problems[2].starts_with("state.toml:6:"));
    CHECK(result.problems[3].starts_with("state.toml:9:"));
}

TEST_CASE("state: the sidebar's menu from before Drives is read into Drives") {
    const StateResult result = parse(R"([sidebar]
places_order = ["home"]
places_hidden = ["filesystem"]
devices_order = ["AAAA-1111"]
devices_hidden = ["/mnt/backup"]
)");
    CHECK(result.problems.empty());
    CHECK(result.state.sidebar_menu ==
          nordend::fs::SidebarRules{.places_order = {"home"},
                                    .places_hidden = {},
                                    .drives_order = {"filesystem", "AAAA-1111"},
                                    .drives_hidden = {"/mnt/backup", "filesystem"}});
    // Written back under the new names only.
    const std::string written = format_state(result.state);
    CHECK(written.find("devices_") == std::string::npos);
    CHECK(written.find("drives_hidden = [\"/mnt/backup\", \"filesystem\"]") != std::string::npos);
}

TEST_CASE("state: a broken file is the defaults; unknown keys are fine") {
    const StateResult broken = parse("[view\nmode = \"grid\"\n");
    CHECK(broken.state == State{});
    REQUIRE(broken.problems.size() == 1);
    CHECK(broken.problems[0].starts_with("state.toml:1:"));

    const StateResult newer = parse("[view]\nmode = \"grid\"\nzoom = 3\n[tabs]\nopen = 2\n");
    CHECK(newer.problems.empty());
    CHECK(newer.state.mode == State::Mode::grid);
}

TEST_CASE("state: the file lives under XDG_STATE_HOME") {
    const char* home = std::getenv("XDG_STATE_HOME");  // NOLINT(concurrency-mt-unsafe)
    REQUIRE(home != nullptr);  // tests/main.cpp points it into the test root
    CHECK(nordend::views::default_state_path() ==
          std::filesystem::path{home} / "nordend" / "state.toml");
}

TEST_CASE("state: the browser gives back what it was given") {
    const TempDir dir;
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    CHECK(browser.state() == State{});  // the browser's defaults are the file's

    State wanted = changed();
    browser.apply(wanted);
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.mode() == Browser::Mode::details);
    CHECK(browser.shows_hidden());
    CHECK_FALSE(browser.sidebar_visible());
    CHECK(browser.details().folder()->order().key == SortKey::modified);
    // The window's part is main's: the browser leaves it at its defaults.
    wanted.window_width = State{}.window_width;
    wanted.window_height = State{}.window_height;
    wanted.maximized = false;
    CHECK(browser.state() == wanted);

    // Narrower than a column's minimum: the view keeps its minimum.
    State narrow = wanted;
    narrow.details_widths = {10.0F, 10.0F, 10.0F};
    browser.apply(narrow);
    for (const float width : browser.state().details_widths) {
        CHECK(width >= 64.0F);
    }
    // After open(), a mode applied is as if chosen.
    State grid = wanted;
    grid.mode = State::Mode::grid;
    browser.apply(grid);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.mode() == Browser::Mode::grid);
}

TEST_CASE("StateKeeper: one write after the last change, flush writes what is left") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "nordend" / "state.toml";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    StateKeeper keeper{loop, pool, file, State{}, 20ms};

    keeper.note(State{});  // nothing changed: nothing to write
    State first;
    first.mode = State::Mode::grid;
    State second = first;
    second.show_hidden = true;
    keeper.note(first);
    keeper.note(second);  // within the delay: only this one is written
    REQUIRE(run_until(loop, [&] { return keeper.saved() == second; }));
    REQUIRE(run_until(loop, [&] { return load_state(file).state == second; }));
    // Where the user has been: the file and the folder made for it are theirs alone.
    struct stat info{};
    REQUIRE(::stat(file.c_str(), &info) == 0);
    CHECK((info.st_mode & 07777U) == 0600);
    REQUIRE(::stat(file.parent_path().c_str(), &info) == 0);
    CHECK((info.st_mode & 07777U) == 0700);

    State third = second;
    third.sidebar_width = 300.0F;
    keeper.note(third);
    keeper.flush();  // at exit: written now, not after the delay
    CHECK(load_state(file).state == third);
    CHECK(load_state(file).problems.empty());
}

TEST_CASE("state: merged, what this window changed over what the file has") {
    // Every field changed here wins: a field left out of merged_state() would fail this.
    State mine = changed();
    mine.tabs = {{.folder = "/a",
                  .mode = State::Mode::grid,
                  .root = {},
                  .cursor = {},
                  .list_size = {},
                  .grid_icon = {}},
                 {.folder = "/b",
                  .mode = State::Mode::details,
                  .root = {},
                  .cursor = {},
                  .list_size = {},
                  .grid_icon = {}}};
    mine.shown_tab = 1;
    mine.palette_recent = {"command:new_tab"};
    CHECK(merged_state(State{}, mine, State{}) == mine);
    // Nothing changed here: the file stays as it is.
    CHECK(merged_state(mine, mine, State{}) == State{});
    // One field each: both kept; fields that go together change together.
    State theirs;
    theirs.show_hidden = true;
    theirs.window_width = 1000;
    State here;
    here.sort_key = SortKey::size;
    here.window_height = 700;
    const State both = merged_state(State{}, here, theirs);
    CHECK(both.show_hidden);
    CHECK(both.sort_key == SortKey::size);
    CHECK(both.window_width == State{}.window_width);  // with the height this window set
    CHECK(both.window_height == 700);
}

TEST_CASE("StateKeeper: two windows keep each other's changes") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "nordend" / "state.toml";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    StateKeeper first{loop, pool, file, State{}, 20ms};
    StateKeeper second{loop, pool, file, State{}, 20ms};

    State one;
    one.sort_key = SortKey::modified;
    first.note(one);
    first.flush();
    State two;
    two.show_hidden = true;
    second.note(two);
    second.flush();  // started before the first wrote: its order stays
    State read = load_state(file).state;
    CHECK(read.sort_key == SortKey::modified);
    CHECK(read.show_hidden);

    // The first one writes again: hidden files stay shown, as the other window left them.
    one.sidebar_width = 320.0F;
    first.note(one);
    first.flush();
    read = load_state(file).state;
    CHECK(read.show_hidden);
    CHECK(read.sidebar_width == 320.0F);
    CHECK(read.sort_key == SortKey::modified);
}

TEST_CASE("StateKeeper: a window's own start is no change; a broken file gets its whole state") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "nordend" / "state.toml";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    State saved = changed();
    saved.tabs = {{.folder = "/a",
                   .mode = State::Mode::grid,
                   .root = {},
                   .cursor = {},
                   .list_size = {},
                   .grid_icon = {}},
                  {.folder = "/b",
                   .mode = State::Mode::details,
                   .root = {},
                   .cursor = {},
                   .list_size = {},
                   .grid_icon = {}}};
    REQUIRE_FALSE(nordend::core::write_file_atomically(file, format_state(saved), {}));

    // Opened on a folder: one tab, so none kept; the other window's tabs stay in the file.
    StateKeeper keeper{loop, pool, file, saved, 20ms};
    keeper.opened_without_tabs();
    State shown = saved;
    shown.tabs.clear();
    shown.shown_tab = 0;
    keeper.note(shown);
    shown.info_expanded = false;
    keeper.note(shown);
    keeper.flush();
    State read = load_state(file).state;
    CHECK(read.tabs == saved.tabs);
    CHECK_FALSE(read.info_expanded);

    // Not TOML any more: this window's whole state goes in.
    REQUIRE_FALSE(nordend::core::write_file_atomically(file, "[view\n", {}));
    shown.show_hidden = false;
    keeper.note(shown);
    keeper.flush();
    read = load_state(file).state;
    CHECK(read.mode == changed().mode);
    CHECK(read.sidebar_width == changed().sidebar_width);
    CHECK_FALSE(read.show_hidden);
}

TEST_CASE("StateKeeper: a change whose write failed goes with the next one") {
    const TempDir dir;
    const std::filesystem::path folder = dir.path / "nordend";
    const std::filesystem::path file = folder / "state.toml";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    StateKeeper keeper{loop, pool, file, State{}, 20ms};
    State state;
    keeper.note(state);
    state.sort_key = SortKey::size;
    keeper.note(state);
    keeper.flush();
    REQUIRE(load_state(file).state.sort_key == SortKey::size);

    std::filesystem::remove(file);
    std::filesystem::create_directory(file);  // nothing can be renamed over it
    state.sort_descending = true;
    keeper.note(state);
    keeper.flush();
    std::filesystem::remove(file);
    CHECK_FALSE(std::filesystem::exists(file));
    state.show_hidden = true;
    keeper.note(state);
    keeper.flush();
    const State read = load_state(file).state;
    CHECK(read.sort_descending);
    CHECK(read.show_hidden);
}

TEST_CASE("StateKeeper: a file that cannot be read is not written over") {
    if (::geteuid() == 0) {
        MESSAGE("root reads anything: skipped");
        return;
    }
    const TempDir dir;
    const std::filesystem::path file = dir.path / "nordend" / "state.toml";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    State theirs;
    theirs.sort_key = SortKey::size;
    REQUIRE_FALSE(nordend::core::write_file_atomically(file, format_state(theirs), {}));
    StateKeeper keeper{loop, pool, file, State{}, 20ms};
    State mine;
    mine.show_hidden = true;
    keeper.note(mine);
    REQUIRE(::chmod(file.c_str(), 0) == 0);
    keeper.flush();  // what another window wrote may be in it: tried again later
    REQUIRE(::chmod(file.c_str(), 0600) == 0);
    CHECK(load_state(file).state == theirs);
    keeper.flush();
    const State read = load_state(file).state;
    CHECK(read.sort_key == SortKey::size);
    CHECK(read.show_hidden);
}

TEST_CASE("state: tabs written and read back, odd names too; one not UTF-8 left out") {
    State s = changed();
    s.tabs = {{.folder = "/home/me/Pictures",
               .mode = State::Mode::columns,
               .root = "/home/me",
               .cursor = "P1 \"2\".ORF",
               .list_size = 3,
               .grid_icon = 192},
              {.folder = "/home/me/a \"quoted\" \\ name\twith tab/città",
               .mode = State::Mode::grid,
               .root = {},
               .cursor = {},
               .list_size = {},
               .grid_icon = {}},
              {.folder = "/mnt/x",
               .mode = State::Mode::details,
               .root = {},
               .cursor = {},
               .list_size = {},
               .grid_icon = {}}};
    s.shown_tab = 1;
    const std::string text = format_state(s);
    const StateResult back = parse(text);
    CHECK(back.problems.empty());
    CHECK(back.state == s);

    // TOML holds only UTF-8: a tab on a name that is not is not written.
    State odd;
    odd.tabs = {{.folder = "/home/me/ok",
                 .mode = State::Mode::grid,
                 .root = {},
                 .cursor = {},
                 .list_size = {},
                 .grid_icon = {}},
                {.folder = std::string{"/home/me/\xff\xfe"},
                 .mode = State::Mode::grid,
                 .root = {},
                 .cursor = {},
                 .list_size = {},
                 .grid_icon = {}},
                {.folder = std::string{"/home/me/\xf5\x80\x80"},
                 .mode = State::Mode::grid,
                 .root = {},
                 .cursor = {},
                 .list_size = {},
                 .grid_icon = {}},
                {.folder = std::string{"/home/me/\xff\x80\x80"},
                 .mode = State::Mode::grid,
                 .root = {},
                 .cursor = {},
                 .list_size = {},
                 .grid_icon = {}}};
    odd.shown_tab = 0;
    const StateResult kept = parse(format_state(odd));
    CHECK(kept.problems.empty());
    REQUIRE(kept.state.tabs.size() == 1);
    CHECK(kept.state.tabs[0].folder == "/home/me/ok");
}

TEST_CASE("state: a tab that cannot be used is left out, and said where") {
    const StateResult result = parse(R"([[tab]]
folder = "relative/path"

[[tab]]
folder = "/ok"
mode = "tree"

[[tab]]
folder = "/fine"
mode = "details"
root = "nope"

[[tab]]
folder = "/kept"
mode = "grid"
shown = true
)");
    REQUIRE(result.state.tabs.size() == 1);
    CHECK(result.state.tabs[0].folder == "/kept");
    CHECK(result.state.tabs[0].mode == State::Mode::grid);
    CHECK(result.state.shown_tab == 0);
    REQUIRE(result.problems.size() == 3);
    CHECK(result.problems[0].starts_with("state.toml:1:"));
    CHECK(result.problems[1].starts_with("state.toml:6:"));
    CHECK(result.problems[2].starts_with("state.toml:11:"));

    const StateResult wrong = parse("tab = 3\n");
    CHECK(wrong.state.tabs.empty());
    CHECK(wrong.problems.size() == 1);
}

TEST_CASE("state: the browser's tabs, kept and brought back as they were") {
    const TempDir dir;
    std::filesystem::create_directories(dir.path / "a" / "deep" / "er");
    std::filesystem::create_directories(dir.path / "b");
    std::filesystem::create_directories(dir.path / "gone");
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto make = [&] {
        return std::make_unique<Browser>(
            loop, pool, watcher, nordend::fs::MimeDatabase::load(), [] {},
            [](nordend::ui::CursorShape /*shape*/) {});
    };
    State saved;
    {
        const std::unique_ptr<Browser> browser = make();
        browser->open(dir.path / "a");
        REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
        CHECK(browser->state().tabs.empty());  // one tab: nothing to restore
        browser->reveal(dir.path / "a", dir.path / "a" / "deep" / "er");  // a > deep > er
        REQUIRE(run_until(loop, [&] {
            return !browser->loading() && !browser->columns().revealing() &&
                   browser->columns().column_count() >= 2;
        }));
        const std::filesystem::path focused = browser->columns().focused_folder()->path();
        CHECK(focused.string().starts_with((dir.path / "a").string()));
        browser->open_tab(dir.path / "gone", false);
        browser->open_tab(dir.path / "b", true);
        browser->set_mode(Browser::Mode::grid);
        REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
        saved = browser->state();
    }
    REQUIRE(saved.tabs.size() == 3);
    CHECK(saved.tabs[0].mode == State::Mode::columns);
    CHECK(saved.tabs[0].root == dir.path / "a");
    CHECK(saved.tabs[1].folder == dir.path / "b");
    CHECK(saved.tabs[1].mode == State::Mode::grid);
    CHECK(saved.tabs[2].folder == dir.path / "gone");
    CHECK(saved.shown_tab == 1);
    // Through the file, as at the next start.
    const StateResult read = parse(format_state(saved));
    REQUIRE(read.problems.empty());
    std::filesystem::remove(dir.path / "gone");

    const std::unique_ptr<Browser> browser = make();
    browser->apply(read.state);
    REQUIRE(browser->restore_tabs(read.state.tabs, read.state.shown_tab,
                                  {.folder = dir.path, .opened = {}}));
    REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
    CHECK(browser->tab_count() == 2);  // "gone" is gone
    CHECK(browser->active_tab() == 1);
    REQUIRE(browser->tab_titles().size() == 2);
    // A columns tab in the background unfolds as its watches come in: titled by the last.
    CHECK(run_until(loop, [&] {
        return browser->tab_titles()[0] == saved.tabs[0].folder.filename().string();
    }));
    CHECK(browser->tab_titles()[1] == "b");
    CHECK(browser->mode() == Browser::Mode::grid);
    browser->select_tab(0);
    CHECK(browser->mode() == Browser::Mode::columns);
    REQUIRE(run_until(loop, [&] { return browser->columns().column_count() >= 2; }));
    CHECK(browser->columns().column(0).folder().path() == dir.path / "a");

    // Nothing to restore: false, and the start opens its folder.
    const std::unique_ptr<Browser> empty = make();
    CHECK_FALSE(empty->restore_tabs({}, 0, {.folder = dir.path, .opened = {}}));
    // Only a gone folder: the tab opens the start folder instead.
    int started = 0;
    CHECK(empty->restore_tabs({{.folder = dir.path / "gone",
                                .mode = State::Mode::grid,
                                .root = {},
                                .cursor = {},
                                .list_size = {},
                                .grid_icon = {}}},
                              0, {.folder = dir.path / "b", .opened = [&] { ++started; }}));
    REQUIRE(run_until(loop, [&] { return !empty->loading(); }));
    CHECK(started == 1);  // no tab kept: the state forgets them
    CHECK(empty->tab_count() == 1);
    REQUIRE(empty->grid().folder() != nullptr);
    CHECK(empty->grid().folder()->path() == dir.path / "b");
}

TEST_CASE("state: the lists' and the grid's size, and what is not one") {
    for (const int size : {384, 512}) {
        State large;
        large.grid_icon = size;
        const auto restored = parse(format_state(large));
        CHECK(restored.problems.empty());
        CHECK(restored.state.grid_icon == size);
        CHECK(Browser::grid_index(size) != nordend::views::kUsualGridSize);
    }
    const StateResult good = parse("[view]\nlist_size = \"largest\"\ngrid_icon = 48\n");
    CHECK(good.problems.empty());
    CHECK(good.state.list_size == 4);
    CHECK(good.state.grid_icon == 48);
    const StateResult bad = parse("[view]\nlist_size = \"huge\"\ngrid_icon = 100\n");
    CHECK(bad.state.list_size == State{}.list_size);
    CHECK(bad.state.grid_icon == State{}.grid_icon);
    REQUIRE(bad.problems.size() == 2);
    CHECK(bad.problems[0].find("view.list_size") != std::string::npos);
    CHECK(bad.problems[1].find("view.grid_icon") != std::string::npos);
}

TEST_CASE("state: a tab written before tabs had a zoom takes the window's") {
    const TempDir dir;
    std::filesystem::create_directories(dir.path / "a");
    std::filesystem::create_directories(dir.path / "b");
    const StateResult read =
        parse(std::format(R"([view]
list_size = "larger"
grid_icon = 128

[[tab]]
folder = "{}"
mode = "details"

[[tab]]
folder = "{}"
mode = "details"
list_size = "small"
shown = true
)",
                          (dir.path / "a").string(), (dir.path / "b").string()));
    REQUIRE(read.problems.empty());
    CHECK_FALSE(read.state.tabs[0].list_size);
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.apply(read.state);
    REQUIRE(browser.restore_tabs(read.state.tabs, read.state.shown_tab,
                                 {.folder = dir.path, .opened = {}}));
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.details().list_size() == 0);  // "small", its own
    browser.select_tab(0);
    CHECK(browser.details().list_size() == 3);  // "larger", the window's
    CHECK(browser.grid().icon_size() == 128.0F);
}

TEST_CASE("state: extra trash tops round-trip, ignore invalid entries and merge across windows") {
    State s;
    s.extra_trashes = {"/mnt/btrfs/sub1", "/home/me/projekty"};
    const StateResult round = parse(format_state(s));
    CHECK(round.problems.empty());
    CHECK(round.state.extra_trashes == s.extra_trashes);

    const StateResult filtered =
        parse("[trash]\nextra = [\"relative\", \"\", \"/mnt/a\", \"/mnt/a\", \"/mnt/b\"]\n");
    CHECK(filtered.problems.empty());
    CHECK(filtered.state.extra_trashes == std::vector<std::filesystem::path>{"/mnt/a", "/mnt/b"});

    const StateResult bad = parse("[trash]\nextra = \"/mnt/a\"\n");
    CHECK(bad.state.extra_trashes.empty());
    REQUIRE(bad.problems.size() == 1);
    CHECK(bad.problems[0].find("trash.extra") != std::string::npos);

    State base;
    State mine = base;
    mine.extra_trashes = {"/mnt/sub1"};
    State theirs = base;
    theirs.extra_trashes = {"/mnt/sub2"};
    const State merged = merged_state(base, mine, theirs);
    CHECK(merged.extra_trashes == std::vector<std::filesystem::path>{"/mnt/sub2", "/mnt/sub1"});
}

TEST_CASE("state: merge_extra_trashes combines state and picker lists with deduplication and cap") {
    using Paths = std::vector<std::filesystem::path>;
    using nordend::views::merge_extra_trashes;

    // Entry only in the first list, or only in the second.
    CHECK(merge_extra_trashes(Paths{"/mnt/sub1"}, Paths{}) == Paths{"/mnt/sub1"});
    CHECK(merge_extra_trashes(Paths{}, Paths{"/mnt/sub2"}) == Paths{"/mnt/sub2"});

    // Entries in both lists: first's order kept, duplicates dropped.
    CHECK(merge_extra_trashes(Paths{"/mnt/a", "/mnt/b", "/mnt/a"},
                              Paths{"/mnt/b", "/mnt/c", "/mnt/c"}) ==
          Paths{"/mnt/a", "/mnt/b", "/mnt/c"});

    // Combined count capped at State::kMaxExtraTrashes.
    Paths first;
    Paths second;
    for (std::size_t i = 0; i < 40; ++i) {
        first.emplace_back(std::format("/mnt/first/{}", i));
        second.emplace_back(std::format("/mnt/second/{}", i));
    }
    second.insert(second.begin(), first.front());  // duplicate should not consume a slot
    const Paths capped = merge_extra_trashes(first, second);
    REQUIRE(capped.size() == State::kMaxExtraTrashes);
    for (std::size_t i = 0; i < 40; ++i) {
        CHECK(capped[i] == first[i]);
    }
    for (std::size_t i = 40; i < State::kMaxExtraTrashes; ++i) {
        CHECK(capped[i] == std::filesystem::path{std::format("/mnt/second/{}", i - 40)});
    }
}

TEST_CASE("state: details column widths outside range clamp instead of reverting to defaults") {
    State s;
    s.details_widths = {110.0F, 150.0F, 1200.0F};
    const StateResult wide = parse(format_state(s));
    CHECK(wide.problems.empty());
    CHECK(wide.state.details_widths[0] == 110.0F);
    CHECK(wide.state.details_widths[1] == 150.0F);
    CHECK(wide.state.details_widths[2] == 800.0F);

    const StateResult narrow = parse("[details]\nsize_width = 10\n");
    CHECK(narrow.problems.empty());
    CHECK(narrow.state.details_widths[0] == 48.0F);

    const StateResult invalid = parse("[details]\ntype_width = -5\n");
    CHECK(invalid.state.details_widths[2] == State{}.details_widths[2]);
    CHECK(invalid.problems.size() == 1);
}

TEST_CASE("state: plan_startup_preload resolves paths, symlinks, dotdot, tabs, and home") {
    using nordend::views::plan_startup_preload;
    using nordend::views::StartupPreload;

    const TempDir dir;
    const std::filesystem::path base = std::filesystem::canonical(dir.path);
    const std::filesystem::path sub = base / "sub";
    const std::filesystem::path real = base / "real";
    const std::filesystem::path deep = real / "deep";
    std::filesystem::create_directories(sub);
    std::filesystem::create_directories(deep);
    std::filesystem::create_directory_symlink(real, base / "abs_link");
    std::filesystem::create_directory_symlink("../real", sub / "rel_link");
    std::filesystem::create_directory_symlink(base / "loop_b", base / "loop_a");
    std::filesystem::create_directory_symlink(base / "loop_a", base / "loop_b");

    const std::string mounts = "20 1 8:1 / / rw,relatime - ext4 /dev/nvme0n1p1 rw\n";
    State state;
    state.sort_key = SortKey::size;
    state.sort_descending = true;

    // Absolute argument.
    const StartupPreload abs = plan_startup_preload(real, state, false, nullptr, sub, base, mounts);
    CHECK(abs.directory == real);
    CHECK(abs.order.key == SortKey::size);
    CHECK(abs.order.descending);

    // Relative argument and ".." traversal.
    const StartupPreload rel =
        plan_startup_preload("../real/deep/..", state, false, nullptr, sub, base, mounts);
    CHECK(rel.directory == real);

    // Absolute and relative symlinks.
    CHECK(plan_startup_preload(base / "abs_link", state, false, nullptr, sub, base, mounts)
              .directory == real);
    CHECK(plan_startup_preload("rel_link", state, false, nullptr, sub, base, mounts).directory ==
          real);
    CHECK(plan_startup_preload(base / "abs_link/deep/..", state, false, nullptr, sub, base, mounts)
              .directory == real);

    // Symlink loop is rejected cleanly.
    CHECK(plan_startup_preload(base / "loop_a", state, false, nullptr, sub, base, mounts)
              .directory.empty());

    // Home fallback when no CLI target and no restorable tabs.
    State virtual_only = state;
    virtual_only.tabs = {
        {.folder = nordend::fs::trash_path(), .root = {}, .cursor = {}},
        {.folder = nordend::fs::search_path(real, "foo"), .root = {}, .cursor = {}},
    };
    CHECK(plan_startup_preload({}, virtual_only, false, nullptr, sub, real, mounts).directory ==
          real);

    // Restored tabs: active tab with split view, columns unfolding from root, and per-folder sort.
    State tabbed = state;
    tabbed.folder_views = State::FolderViews{{{.folder = deep,
                                               .mode = State::Mode::columns,
                                               .sort_key = SortKey::modified,
                                               .sort_descending = false}}};
    State::Tab first_tab{.folder = sub, .mode = State::Mode::details, .root = {}, .cursor = {}};
    State::Tab active_tab{
        .folder = real,
        .mode = State::Mode::grid,
        .root = {},
        .cursor = {},
        .split =
            State::Tab::Split{
                .folder = deep, .mode = State::Mode::columns, .root = real, .cursor = {}},
        .split_active = true,
    };
    tabbed.tabs = {
        {.folder = nordend::fs::trash_path(), .root = {}, .cursor = {}},  // skipped before active
        first_tab,
        active_tab,
    };
    tabbed.shown_tab = 2;

    // Active split is in columns mode with root=real containing deep -> preload opens root first,
    // using the folder view's sort order for deep.
    const StartupPreload split_cols =
        plan_startup_preload({}, tabbed, true, nullptr, sub, base, mounts);
    CHECK(split_cols.directory == real);
    CHECK(split_cols.order.key == SortKey::modified);
    CHECK_FALSE(split_cols.order.descending);

    // With split_active=false, the primary pane (real, grid) is chosen.
    tabbed.tabs[2].split_active = false;
    const StartupPreload primary =
        plan_startup_preload({}, tabbed, true, nullptr, sub, base, mounts);
    CHECK(primary.directory == real);
    CHECK(primary.order.key == SortKey::size);

    // Columns root outside folder does not unfold from root: opens folder directly.
    tabbed.tabs[2].split_active = true;
    tabbed.tabs[2].split =
        State::Tab::Split{.folder = deep, .mode = State::Mode::columns, .root = sub, .cursor = {}};
    CHECK(plan_startup_preload({}, tabbed, false, nullptr, sub, base, mounts).directory == deep);
}

TEST_CASE("state: plan_startup_preload skips virtual, remote, FUSE, autofs, and removable paths") {
    using nordend::views::plan_startup_preload;

    const TempDir dir;
    const std::filesystem::path base = std::filesystem::canonical(dir.path);
    const std::filesystem::path nfs = base / "nfs";
    const std::filesystem::path sshfs = base / "sshfs";
    const std::filesystem::path gvfs = base / "gvfs";
    const std::filesystem::path fuseblk = base / "fuseblk";
    const std::filesystem::path fuse = base / "fuse";
    const std::filesystem::path autofs = base / "autofs";
    std::filesystem::create_directories(nfs);
    std::filesystem::create_directories(sshfs);
    std::filesystem::create_directories(gvfs);
    std::filesystem::create_directories(fuseblk);
    std::filesystem::create_directories(fuse);
    std::filesystem::create_directories(autofs);
    std::filesystem::create_directory_symlink(nfs, base / "link_to_nfs");
    std::filesystem::create_directory_symlink(autofs, base / "link_to_autofs");

    const std::string mounts = std::format(
        "20 1 8:1 / / rw,relatime - ext4 /dev/nvme0n1p1 rw\n"
        "21 20 0:40 / {} rw - nfs4 server:/share rw\n"
        "22 20 0:41 / {} rw - fuse.sshfs user@host:/ rw\n"
        "23 20 0:42 / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "24 20 8:17 / {} rw - fuseblk /dev/sdb1 rw\n"
        "25 20 0:43 / {} rw - fuse custom rw\n"
        "26 20 0:44 / {} rw - autofs systemd-1 rw\n",
        nfs.string(), sshfs.string(), gvfs.string(), fuseblk.string(), fuse.string(),
        autofs.string());

    const State state;
    const auto check_rejected = [&](const std::filesystem::path& target) {
        CHECK(plan_startup_preload(target, state, false, nullptr, base, base, mounts)
                  .directory.empty());
    };

    // Network URI, virtual trash and search.
    check_rejected("smb://server/share");
    check_rejected("sftp://host/home");
    check_rejected(nordend::fs::trash_path());
    check_rejected(nordend::fs::search_path(base, "query"));

    // Mounted network share, FUSE variants, autofs, and symlinks pointing into them.
    check_rejected(nfs);
    check_rejected(nfs / "sub");
    check_rejected(base / "link_to_nfs");
    check_rejected(sshfs);
    check_rejected(gvfs / "smb-share:server=x");
    check_rejected(fuseblk);
    check_rejected(fuse);
    check_rejected(autofs);
    check_rejected(base / "link_to_autofs");

    // Removable mount trees even when backed by a local filesystem type.
    check_rejected("/run/media/user/USB");
    check_rejected("/media/disk/photos");

    // Empty mountinfo is rejected safely.
    CHECK(plan_startup_preload(base, state, false, nullptr, base, base, "").directory.empty());
}

TEST_CASE("state: saved-tab preload checks mount text only and keeps raw paths") {
    using nordend::views::plan_startup_preload;

    const TempDir dir;
    const std::filesystem::path base = std::filesystem::canonical(dir.path);
    const std::filesystem::path real = base / "real";
    const std::filesystem::path nfs = base / "nfs";
    const std::filesystem::path sshfs = base / "sshfs";
    const std::filesystem::path fuseblk = base / "fuseblk";
    std::filesystem::create_directories(real);
    std::filesystem::create_directories(nfs);
    std::filesystem::create_directories(sshfs);
    std::filesystem::create_directories(fuseblk);
    std::filesystem::create_directory_symlink(real, base / "local_link");
    std::filesystem::create_directory_symlink(nfs, base / "link_to_nfs");
    std::filesystem::create_directory_symlink(base / "loop_b", base / "loop_a");
    std::filesystem::create_directory_symlink(base / "loop_a", base / "loop_b");

    const std::string mounts = std::format(
        "20 1 8:1 / / rw,relatime - ext4 /dev/nvme0n1p1 rw\n"
        "21 20 8:16 / /mnt/sleeping-hdd rw,relatime - ext4 /dev/sda1 rw\n"
        "22 20 0:40 / {} rw - nfs4 server:/share rw\n"
        "23 20 0:41 / {} rw - fuse.sshfs user@host:/ rw\n"
        "24 20 8:17 / {} rw - fuseblk /dev/sdb1 rw\n",
        nfs.string(), sshfs.string(), fuseblk.string());

    const auto plan_tab = [&](const std::filesystem::path& folder) {
        State state;
        state.tabs = {{.folder = folder, .mode = State::Mode::details, .root = {}, .cursor = {}}};
        state.shown_tab = 0;
        return plan_startup_preload({}, state, false, nullptr, base, base, mounts);
    };

    // Missing path on a fast mount and symlinks on a fast mount (including one pointing to NFS or
    // looping) return the raw path verbatim without calling readlink on disk.
    const std::filesystem::path missing = "/mnt/sleeping-hdd/projects/missing";
    CHECK(plan_tab(missing).directory == missing);
    CHECK(plan_tab(base / "local_link").directory == base / "local_link");
    CHECK(plan_tab(base / "link_to_nfs").directory == base / "link_to_nfs");
    CHECK(plan_tab(base / "loop_a").directory == base / "loop_a");

    // Saved tabs directly on network, FUSE, or removable mounts still produce an empty plan.
    CHECK(plan_tab(nfs).directory.empty());
    CHECK(plan_tab(nfs / "sub").directory.empty());
    CHECK(plan_tab(sshfs).directory.empty());
    CHECK(plan_tab(fuseblk).directory.empty());
    CHECK(plan_tab("/run/media/user/USB").directory.empty());
}
