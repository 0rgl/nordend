#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/views/breadcrumb.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/command_palette.hpp"
#include "nordend/views/file_finder.hpp"
#include "nordend/views/folder.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::ChangedPaths;
using nordend::fs::DirectoryModel;
using nordend::fs::Entry;
using nordend::fs::is_search;
using nordend::fs::NameQuery;
using nordend::fs::search_again;
using nordend::fs::search_folder;
using nordend::fs::search_path;
using nordend::fs::search_place;
using nordend::fs::SearchOptions;
using nordend::fs::SearchResult;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

void write_file(const fs::path& path, std::string_view text = "x") {
    fs::create_directories(path.parent_path());
    std::ofstream{path} << text;
}

std::string read_file(const fs::path& path) {
    std::ifstream in{path};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

// Every path below root with what is in it.
Names tree(const fs::path& root) {
    Names out;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator{root}) {
        out.push_back(entry.path().lexically_relative(root).string() +
                      (entry.is_regular_file() ? "=" + read_file(entry.path()) : ""));
    }
    std::ranges::sort(out);
    return out;
}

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

// Keeps the loop running for a while, for something that must not happen.
void wait(EventLoop& loop, std::chrono::milliseconds time) {
    const auto end = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
    loop.run();
    loop.remove(end);
}

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

constexpr Modifiers kCtrl{.ctrl = true};
constexpr Modifiers kShift{.shift = true};
constexpr Modifiers kCtrlShift{.ctrl = true, .shift = true};

struct Found {
    Names names;  // in the order found
    std::vector<Entry> entries;
    SearchResult result;
};

Found search(const fs::path& root, std::string query, const SearchOptions& options = {}) {
    Found out;
    out.result = search_folder({.root = root, .query = std::move(query)}, options, CancelToken{},
                               [&out](std::vector<Entry> found) {
                                   for (Entry& entry : found) {
                                       out.names.push_back(entry.name);
                                       out.entries.push_back(std::move(entry));
                                   }
                               });
    return out;
}

Names sorted(Names names) {
    std::ranges::sort(names);
    return names;
}

Names names_of(const std::vector<Entry>& entries) {
    Names names;
    names.reserve(entries.size());
    for (const Entry& entry : entries) {
        names.push_back(entry.name);
    }
    return names;
}

}  // namespace

TEST_CASE("search path: the folder and the query come back from it") {
    for (const char* root : {"/", "/home/me/Photos", "/a b/%2F/?x"}) {
        for (const char* query : {"*.orf", "a/b", "100%", "%2F", "zażółć ?", "?", ".."}) {
            CAPTURE(root);
            CAPTURE(query);
            const fs::path path = search_path(root, query);
            CHECK(is_search(path));
            CHECK(search_place(path).root == root);
            CHECK(search_place(path).query == query);
            CHECK_FALSE(fs::exists(path));
        }
    }
    for (const char* path : {"/home/me", "/", "trash:///", "", "search:/x"}) {
        CAPTURE(path);
        CHECK_FALSE(is_search(path));
        CHECK(search_place(path).root.empty());
    }
}

TEST_CASE("search query: words anywhere in the name, globs for the whole name") {
    const auto matches = [](std::string_view query, std::string_view name) {
        return NameQuery{query}.matches(name);
    };
    CHECK(matches("orf", "P1.ORF"));
    CHECK(matches("P1", "p1.orf"));
    CHECK(matches("trip 2026", "2026 Trip.jpg"));
    CHECK_FALSE(matches("trip 2027", "2026 Trip.jpg"));
    CHECK_FALSE(matches("prf", "P1.ORF"));  // scattered letters
    CHECK(matches("*.orf", "P1.ORF"));
    CHECK_FALSE(matches("*.orf", "P1.ORF.xmp"));
    CHECK(matches("p?.orf", "P1.orf"));
    CHECK(matches("p1 *.xmp", "P1.ORF.xmp"));
    CHECK(matches("[x]", "a[x].txt"));  // brackets alone are text
    CHECK(NameQuery{""}.empty());
    CHECK(NameQuery{"  "}.empty());
    CHECK_FALSE(matches("", "a"));
}

TEST_CASE("search: below the folder, the nearest first, types and sort keys of the plain names") {
    const TempDir dir;
    write_file(dir.path / "z" / "deep" / "P10.ORF");
    write_file(dir.path / "z" / "P2.orf");
    write_file(dir.path / "p1.orf");
    write_file(dir.path / "b" / "orf.txt");
    write_file(dir.path / "b" / "Makefile");
    write_file(dir.path / ".hidden" / "p3.orf");
    fs::create_directories(dir.path / "orf folder");
    fs::create_directory_symlink(dir.path / "z", dir.path / "link");
    fs::create_symlink("nowhere", dir.path / "broken.orf");

    const Found found = search(dir.path, "orf", {.mime = nordend::fs::MimeDatabase::load()});
    CHECK_FALSE(found.result.error);
    CHECK_FALSE(found.result.truncated);
    CHECK(sorted(found.names) ==
          Names{"b/orf.txt", "broken.orf", "orf folder", "p1.orf", "z/P2.orf", "z/deep/P10.ORF"});
    CHECK(found.names.back() == "z/deep/P10.ORF");
    for (const Entry& entry : found.entries) {
        CAPTURE(entry.name);
        CHECK(entry.sort_key == nordend::fs::make_sort_key(entry.file_name()));
        CHECK(entry.is_directory() == (entry.name == "orf folder"));
    }
    CHECK(sorted(search(dir.path, "*.orf", {.mime = {}, .hidden = true}).names) ==
          Names{".hidden/p3.orf", "broken.orf", "p1.orf", "z/P2.orf", "z/deep/P10.ORF"});

    // The folder itself does not match, only what is in it; a query may not climb out.
    CHECK(search(dir.path / "z", "z").names.empty());
    CHECK(search(dir.path / "z", "../p1").names.empty());
    CHECK(search(dir.path, "").names.empty());
    CHECK(search(dir.path / "gone", "orf").result.error);
}

TEST_CASE("search: stops at the limit and says so") {
    const TempDir dir;
    for (int i = 0; i < 30; ++i) {
        write_file(dir.path / std::format("{}", i % 3) / std::format("f{}.txt", i));
    }
    const Found all = search(dir.path, "*.txt", {.mime = {}, .hidden = false, .limit = 30});
    CHECK(all.names.size() == 30);
    CHECK_FALSE(all.result.truncated);
    const Found some = search(dir.path, "*.txt", {.mime = {}, .hidden = false, .limit = 29});
    CHECK(some.names.size() == 29);
    CHECK(some.result.truncated);
}

TEST_CASE("search again: only changed paths, never through a link") {
    const TempDir dir;
    const fs::path root = dir.path / "root";
    write_file(root / "a.orf");
    write_file(root / "sub" / "b.orf");
    write_file(root / "sub" / "deep" / "c.orf");
    write_file(root / "sub" / "b.orf.xmp");
    write_file(dir.path / "outside" / "d.orf");
    fs::create_directory_symlink(dir.path / "outside", root / "link");
    const auto again = [&root](Names changed, std::string query, bool hidden = false) {
        return sorted(names_of(search_again({.root = root, .query = std::move(query)},
                                            ChangedPaths{std::move(changed)},
                                            {.mime = {}, .hidden = hidden}, CancelToken{})
                                   .entries));
    };
    CHECK(again({"a.orf"}, "orf") == Names{"a.orf"});
    CHECK(again({"a.orf", "gone.orf"}, "orf") == Names{"a.orf"});
    CHECK(again({"a.orf"}, "jpg").empty());
    CHECK(again({"sub"}, "*.orf") == Names{"sub/b.orf", "sub/deep/c.orf"});
    CHECK(again({"sub", "sub/deep", "sub/b.orf"}, "*.orf") ==
          Names{"sub/b.orf", "sub/deep/c.orf"});  // each once
    CHECK(again({"link"}, "orf").empty());
    CHECK(again({"link/d.orf"}, "orf").empty());
    CHECK(again({"../outside/d.orf"}, "orf").empty());
    // A darktable sidecar goes with its photo.
    CHECK(again({"sub/b.orf"}, "*.xmp") == Names{"sub/b.orf.xmp"});

    const ChangedPaths changed{{"sub/b.orf"}};
    CHECK(changed.covers("sub/b.orf"));
    CHECK(changed.covers("sub/b.orf.xmp"));
    CHECK(changed.covers("sub/b_01.orf.xmp"));
    CHECK(changed.covers("sub/b.xmp"));
    CHECK_FALSE(changed.covers("sub/bc.orf"));
    CHECK_FALSE(changed.covers("sub/b_x.orf.xmp"));
    CHECK_FALSE(changed.covers("b.orf"));
    CHECK(ChangedPaths{{"sub"}}.covers("sub/deep/c.orf"));
    CHECK_FALSE(ChangedPaths{{"sub"}}.covers("subway/c.orf"));
}

namespace {

struct ModelFixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load(), 1ms};

    void open(const std::string& query) {
        model.open(search_path(root, query));
        REQUIRE(run_until(loop, [this] { return !model.loading(); }));
    }

    [[nodiscard]] Names names() const { return names_of(model.listing().entries()); }

    bool becomes(const Names& expected) {
        return run_until(loop, [&] { return names() == expected; });
    }
};

}  // namespace

TEST_CASE("search model: sorted by the plain names, F5 and Nordend's changes") {
    ModelFixture f;
    write_file(f.root / "z" / "a10.orf");
    write_file(f.root / "y" / "a9.orf", "long");
    write_file(f.root / "b.orf");
    f.open("*.orf");
    CHECK(f.model.is_search());
    CHECK_FALSE(f.model.is_writable());
    CHECK(f.names() == Names{"y/a9.orf", "z/a10.orf", "b.orf"});

    // Another program's change waits for F5.
    write_file(f.root / "c.orf");
    wait(f.loop, 50ms);
    CHECK(f.names().size() == 3);
    f.model.reload();
    REQUIRE(f.becomes({"y/a9.orf", "z/a10.orf", "b.orf", "c.orf"}));

    fs::remove(f.root / "c.orf");
    fs::rename(f.root / "b.orf", f.root / "z" / "a1.orf");
    f.model.recheck({f.root / "c.orf", f.root / "b.orf", f.root / "z" / "a1.orf"});
    REQUIRE(f.becomes({"z/a1.orf", "y/a9.orf", "z/a10.orf"}));

    // A folder: what was and is inside it.
    fs::rename(f.root / "z", f.root / "w");
    f.model.recheck({f.root / "z", f.root / "w"});
    REQUIRE(f.becomes({"w/a1.orf", "y/a9.orf", "w/a10.orf"}));

    // Elsewhere, or a new file's empty old path: nothing to look at.
    f.model.recheck({f.dir.path / "root2" / "a.orf", f.dir.path / "a.orf", fs::path{}});
    CHECK_FALSE(f.model.searching());
    wait(f.loop, 20ms);
    CHECK(f.names().size() == 3);

    fs::remove_all(f.root);
    f.model.reload();
    REQUIRE(run_until(f.loop, [&f] { return static_cast<bool>(f.model.error()); }));
}

TEST_CASE("search model: hidden files are searched for when they are shown") {
    ModelFixture f;
    write_file(f.root / "a.orf");
    write_file(f.root / ".b.orf");
    write_file(f.root / ".c" / "d.orf");
    f.model.set_filter(false, "");
    f.open("orf");
    CHECK(f.names() == Names{"a.orf"});
    f.model.set_filter(true, "");
    REQUIRE(run_until(f.loop, [&f] { return f.names().size() == 3; }));
    f.model.set_filter(false, "");
    REQUIRE(run_until(f.loop, [&f] { return f.names().size() == 1; }));
}

TEST_CASE("search model: past 10,000 files it stops and says so") {
    ModelFixture f;
    for (std::size_t i = 0; i <= nordend::fs::kMaxSearchResults; ++i) {
        write_file(f.root / std::format("{}", i % 7) / std::format("{}.orf", i), "");
    }
    f.open("*.orf");
    CHECK(f.names().size() == nordend::fs::kMaxSearchResults);
    CHECK_FALSE(f.model.error());
    CHECK(f.model.problem() == "more files match, the nearest are shown");
    fs::remove(f.root / "0" / "0.orf");
    f.model.reload();
    REQUIRE(run_until(f.loop, [&f] { return f.model.problem().empty(); }));
    CHECK(f.names().size() == nordend::fs::kMaxSearchResults);

    // Renamed while the list is full: it stays in it.
    fs::rename(f.root / "1" / "1.orf", f.root / "1" / "new.orf");
    f.model.recheck({f.root / "1" / "1.orf", f.root / "1" / "new.orf"});
    REQUIRE(run_until(f.loop, [&f] { return std::ranges::contains(f.names(), "1/new.orf"); }));
    CHECK(f.names().size() == nordend::fs::kMaxSearchResults);
}

TEST_CASE("search model: a folder with more files than the limit arrives, and it says so") {
    ModelFixture f;
    write_file(f.root / "a.orf");
    f.open("*.orf");
    for (std::size_t i = 0; i <= nordend::fs::kMaxSearchResults; ++i) {
        write_file(f.root / "new" / std::format("{}.orf", i), "");
    }
    f.model.recheck({f.root / "new"});
    REQUIRE(run_until(f.loop, [&f] { return !f.model.problem().empty(); }));
    CHECK(f.names().size() == nordend::fs::kMaxSearchResults);
    CHECK(std::ranges::contains(f.names(), "a.orf"));
}

TEST_CASE("search model: a disk that does not answer holds no worker") {
    ModelFixture f;
    write_file(f.root / "a.orf");
    std::promise<void> answers;
    const auto held = f.watcher.probe(
        f.root,
        [answered = answers.get_future().share()](const CancelToken& /*token*/) {
            answered.wait();
            return true;
        },
        [](bool /*there*/) {});
    f.model.open(search_path(f.root, "*.orf"));
    for (int i = 0; i < 4; ++i) {
        f.model.reload();
    }
    bool worked = false;
    const auto other = f.pool.submit(
        nordend::core::Priority::visible, [](const CancelToken& /*token*/) { return true; },
        [&worked](bool done) { worked = done; });
    CHECK(run_until(f.loop, [&worked] { return worked; }));
    CHECK(f.model.searching());
    answers.set_value();
    REQUIRE(f.becomes({"a.orf"}));
}

TEST_CASE("search: a disk that is not mounted is not an empty result") {
    const TempDir dir;
    fs::create_directories(dir.path / "nas");
    const fs::path fstab = dir.path / "fstab";
    std::ofstream{fstab} << "server:/photos " << (dir.path / "nas").string()
                         << " nfs defaults 0 0\n";
    const auto result = nordend::fs::search_folder(
        {.root = dir.path / "nas", .query = "a"}, {.mime = {}, .fstab = fstab},
        nordend::core::CancelToken{}, [](const auto& /*found*/) {});
    CHECK(result.error == std::errc::no_such_device);
    CHECK(result.problem.contains("server:/photos"));
}

namespace {

// a/{shot.orf "top", one.txt, photos/{shot.orf "photos", album/shot.orf "album"}}. The same name
// everywhere: an operation on a wrong path would find a file.
struct Fixture {
    TempDir dir;
    fs::path a = dir.path / "a";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    std::vector<fs::path> opened;

    Fixture() {
        write_file(a / "one.txt");
        write_file(a / "shot.orf", "top");
        write_file(a / "photos" / "shot.orf", "photos");
        write_file(a / "photos" / "album" / "shot.orf", "album");
        browser.set_home_trash(dir.path / "Trash");
        browser.set_open_handler(
            [this](const fs::path& directory, const std::vector<Entry>& files) {
                for (const Entry& file : files) {
                    opened.push_back(directory / file.name);
                }
            });
        browser.open(a);
        REQUIRE(settle());
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
    }

    bool settle() {
        return run_until(loop,
                         [this] { return !browser.loading() && browser.transfers_pending() == 0; });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    [[nodiscard]] std::shared_ptr<Folder> folder() {
        switch (browser.mode()) {
            case Browser::Mode::details:
                return browser.details().folder();
            case Browser::Mode::grid:
                return browser.grid().folder();
            case Browser::Mode::columns:
                return browser.columns().focused_folder();
        }
        return nullptr;
    }

    void find(const std::string& query) {
        REQUIRE(press(key(XKB_KEY_f, kCtrl)));
        REQUIRE(browser.command_palette().external());
        browser.command_palette().set_query(query);
        REQUIRE(run_until(loop, [this] {
            const nordend::views::FileFinder* finder = browser.file_finder();
            return finder != nullptr && !finder->scanning() && !finder->matching();
        }));
    }

    void results(const std::string& query) {
        find(query);
        REQUIRE(press(key(XKB_KEY_Return, kCtrl)));
        REQUIRE(settle());
        REQUIRE(folder()->is_search());
    }

    [[nodiscard]] Names names() { return names_of(folder()->entries()); }

    bool becomes(const Names& expected) {
        return run_until(loop, [&] { return sorted(names()) == expected; });
    }

    [[nodiscard]] Names menu_ids() {
        Names ids;
        browser.open_menu_from_keyboard();
        for (const nordend::views::MenuItem& item : browser.context_menu().items()) {
            ids.push_back(item.id);
        }
        browser.context_menu().close();
        return ids;
    }

    bool choose(const std::string& id) {
        browser.open_menu_from_keyboard();
        const std::vector<nordend::views::MenuItem> items = browser.context_menu().items();
        browser.context_menu().close();
        const auto item = std::ranges::find(items, id, &nordend::views::MenuItem::id);
        if (item == items.end()) {
            return false;
        }
        item->action();
        return true;
    }
};

constexpr std::string_view kAlbumShot = "photos/album/shot.orf";

}  // namespace

TEST_CASE("results as a folder: Ctrl+Enter opens them, Back returns, Forward searches again") {
    Fixture f;
    f.find("");
    CHECK(f.browser.command_palette().more().label.empty());
    f.press(key(XKB_KEY_Escape));
    f.results("shot");
    CHECK_FALSE(f.browser.command_palette().is_open());
    CHECK(f.browser.file_finder() == nullptr);
    CHECK(sorted(f.names()) == Names{"photos/album/shot.orf", "photos/shot.orf", "shot.orf"});
    CHECK(f.folder()->base() == f.a);
    CHECK(f.browser.tab_titles().front() == "Results for “shot”");

    f.press(key(XKB_KEY_Left, {.alt = true}));
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.a);
    fs::remove(f.a / "shot.orf");
    f.press(key(XKB_KEY_Right, {.alt = true}));
    REQUIRE(f.settle());
    CHECK(sorted(f.names()) == Names{"photos/album/shot.orf", "photos/shot.orf"});

    // Backspace: the folder searched.
    f.press(key(XKB_KEY_BackSpace));
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.a);
}

TEST_CASE("results as a folder: every view, files open where they are") {
    Fixture f;
    f.results("shot");
    for (const Browser::Mode mode :
         {Browser::Mode::details, Browser::Mode::grid, Browser::Mode::columns}) {
        CAPTURE(static_cast<int>(mode));
        f.browser.set_mode(mode);
        REQUIRE(f.settle());
        REQUIRE(f.folder()->is_search());
        REQUIRE(f.names().size() == 3);
        if (mode == Browser::Mode::columns) {
            CHECK(f.browser.columns().column_count() == 1);
        }
        f.opened.clear();
        f.folder()->select_name(std::string{kAlbumShot});
        f.press(key(XKB_KEY_Return));
        CHECK(f.opened == std::vector<fs::path>{f.a / kAlbumShot});
    }
}

TEST_CASE("results as a folder: a folder found opens, Back returns to the results") {
    for (const Browser::Mode mode :
         {Browser::Mode::details, Browser::Mode::grid, Browser::Mode::columns}) {
        CAPTURE(static_cast<int>(mode));
        Fixture f;
        f.browser.set_mode(mode);
        REQUIRE(f.settle());
        f.results("album");
        REQUIRE(f.names() == Names{"photos/album"});
        f.folder()->select_name("photos/album");
        f.press(key(XKB_KEY_Return));
        REQUIRE(f.settle());
        CHECK(f.folder()->path() == f.a / "photos" / "album");
        f.press(key(XKB_KEY_Left, {.alt = true}));
        REQUIRE(f.settle());
        CHECK(f.folder()->is_search());
        CHECK(f.names() == Names{"photos/album"});
    }
}

TEST_CASE("results as a folder: Show in Folder goes to the file") {
    Fixture f;
    f.results("shot");
    f.folder()->select_name(std::string{kAlbumShot});
    REQUIRE(f.choose("show_in_folder"));
    REQUIRE(run_until(f.loop, [&f] {
        const nordend::fs::Entry* const cursor = f.folder()->cursor_entry();
        return f.folder()->path() == f.a / "photos" / "album" && cursor != nullptr &&
               cursor->name == "shot.orf";
    }));
}

TEST_CASE("results as a folder: nothing is changed from it") {
    for (const Browser::Mode mode :
         {Browser::Mode::details, Browser::Mode::grid, Browser::Mode::columns}) {
        CAPTURE(static_cast<int>(mode));
        Fixture f;
        // Something to paste.
        f.folder()->select_name("one.txt");
        f.browser.take_selection(false);
        f.browser.set_mode(mode);
        REQUIRE(f.settle());
        f.results("shot");
        const Names before = tree(f.dir.path);
        f.folder()->select_name("photos/shot.orf");

        const std::vector<std::pair<std::string, std::function<void()>>> operations{
            {"Delete", [&f] { f.press(key(XKB_KEY_Delete)); }},
            {"Shift+Delete", [&f] { f.press(key(XKB_KEY_Delete, kShift)); }},
            {"F2", [&f] { f.press(key(XKB_KEY_F2)); }},
            {"Shift+F2", [&f] { f.press(key(XKB_KEY_F2, kShift)); }},
            {"Ctrl+V", [&f] { f.press(key(XKB_KEY_v, kCtrl)); }},
            {"Ctrl+Shift+N", [&f] { f.press(key(XKB_KEY_N, kCtrlShift)); }},
            {"new file", [&f] { f.browser.new_file("new.txt", {}); }},
            {"compress", [&f] { f.browser.compress(false); }},
            {"links", [&f] { f.browser.create_links(); }},
            {"rename", [&f] { f.browser.rename_entries({{"photos/shot.orf", "x.orf"}}); }},
            {"Ctrl+X", [&f] { f.press(key(XKB_KEY_x, kCtrl)); }},
            {"Ctrl+C", [&f] { f.press(key(XKB_KEY_c, kCtrl)); }},
        };
        for (const auto& [name, run] : operations) {
            CAPTURE(name);
            f.browser.show_message("", false);
            run();
            CHECK(f.browser.status_bar().message() ==
                  "Not available in search results. Use Show in Folder first.");
            CHECK_FALSE(f.browser.confirm_dialog().is_open());
            CHECK_FALSE(f.browser.name_editor().active());
            // Enter would confirm a question or a name.
            REQUIRE(f.settle());
            wait(f.loop, 5ms);
            CHECK(tree(f.dir.path) == before);
        }

        // What was cut or copied there is not on the clipboard: one.txt still is.
        f.browser.open(f.a / "photos");
        REQUIRE(f.settle());
        f.browser.paste();
        REQUIRE(f.settle());
        CHECK(fs::exists(f.a / "photos" / "one.txt"));
        CHECK(read_file(f.a / "photos" / "shot.orf") == "photos");
        CHECK(read_file(f.a / "shot.orf") == "top");
    }
}

TEST_CASE("results as a folder: the menu and the palette offer nothing that changes files") {
    Fixture f;
    f.results("shot");
    f.folder()->select_name("photos/shot.orf");
    const Names ids = f.menu_ids();
    CHECK(std::ranges::contains(ids, "open"));
    CHECK(std::ranges::contains(ids, "show_in_folder"));
    CHECK(std::ranges::contains(ids, "copy_path"));
    Names palette;
    for (const nordend::views::PaletteItem& item : f.browser.palette_items()) {
        palette.push_back(item.id);
    }
    CHECK(std::ranges::contains(palette, "command:refresh"));
    CHECK(std::ranges::contains(palette, "command:show_in_folder"));
    for (const std::string name : {"cut", "copy", "paste", "trash", "erase", "delete", "rename",
                                   "batch_rename", "create_link", "compress", "compress_zip",
                                   "extract_here", "new_folder", "new_file", "add_bookmark"}) {
        CAPTURE(name);
        CHECK_FALSE(std::ranges::contains(ids, name));
        CHECK_FALSE(std::ranges::contains(palette, "command:" + name));
    }
    f.folder()->set_cursor(std::nullopt);
    CHECK(f.menu_ids() == Names{"refresh", "copy_path", "sort"});
}

TEST_CASE("results as a folder: changes made in the other pane show, another program's after F5") {
    Fixture f;
    f.results("shot");
    const std::shared_ptr<Folder> results = f.folder();
    f.browser.open_in_other_pane(f.a / "photos");
    f.browser.switch_pane();
    REQUIRE(f.settle());
    REQUIRE(f.folder()->path() == f.a / "photos");
    const auto becomes = [&](const Names& expected) {
        return run_until(f.loop, [&] { return sorted(names_of(results->entries())) == expected; });
    };

    f.folder()->select_name("shot.orf");
    f.browser.rename_entries({{"shot.orf", "shot2.orf"}});
    CHECK(becomes({"photos/album/shot.orf", "photos/shot2.orf", "shot.orf"}));
    f.browser.undo();
    CHECK(becomes({"photos/album/shot.orf", "photos/shot.orf", "shot.orf"}));
    f.folder()->select_name("shot.orf");
    f.browser.trash();
    CHECK(becomes({"photos/album/shot.orf", "shot.orf"}));
    REQUIRE(f.settle());
    f.browser.undo();
    CHECK(becomes({"photos/album/shot.orf", "photos/shot.orf", "shot.orf"}));
    REQUIRE(f.settle());
    f.browser.new_file("shot.txt", {});
    CHECK(becomes({"photos/album/shot.orf", "photos/shot.orf", "photos/shot.txt", "shot.orf"}));
    // A folder moved with a result in it.
    f.folder()->select_name("album");
    f.browser.take_selection(true);
    f.browser.open(f.a);
    REQUIRE(f.settle());
    f.browser.paste();
    CHECK(becomes({"album/shot.orf", "photos/shot.orf", "photos/shot.txt", "shot.orf"}));

    write_file(f.a / "shot3.orf");
    wait(f.loop, 50ms);
    CHECK(results->entries().size() == 4);
    f.browser.switch_pane();
    f.press(key(XKB_KEY_F5));
    CHECK(run_until(f.loop, [&] { return results->entries().size() == 5; }));
}

TEST_CASE("results as a folder: where each file is, with the folder searched first") {
    Fixture f;
    f.results("shot");
    for (const Entry& entry : f.folder()->entries()) {
        CHECK(f.folder()->path_of(entry) == f.a / entry.name);
        CHECK(entry.file_name() == "shot.orf");
        const fs::path place{f.folder()->place_of(entry)};
        CHECK(place == (fs::path{"a"} / entry.name).parent_path());
    }
}

TEST_CASE("results as a folder: no view of their own in the per-folder views") {
    Fixture f;
    f.browser.set_per_folder(true);
    f.results("shot");
    f.browser.set_mode(Browser::Mode::grid);
    REQUIRE(f.settle());
    CHECK_FALSE(f.browser.has_folder_view());
    const nordend::views::State state = f.browser.state();
    for (const auto& view : state.folder_views.list()) {
        CHECK_FALSE(is_search(view.folder));
    }
}

TEST_CASE("results as a folder: a transfer of very many files searches again") {
    Fixture f;
    for (int i = 0; i < 1'100; ++i) {
        write_file(f.a / "many" / std::format("shot{}.txt", i), "");
    }
    f.results("shot");
    const std::shared_ptr<Folder> results = f.folder();
    REQUIRE(results->entries().size() == 1'103);
    f.browser.open_in_other_pane(f.a / "many");
    f.browser.switch_pane();
    REQUIRE(f.settle());
    f.press(key(XKB_KEY_a, kCtrl));
    f.browser.trash();
    CHECK(run_until(f.loop, [&] { return results->entries().size() == 3; }));
}

TEST_CASE("results as a folder: F5 does nothing in a real folder") {
    Fixture f;
    f.press(key(XKB_KEY_F5));
    CHECK_FALSE(f.browser.loading());
    CHECK(f.folder()->entries().size() == 3);
}

TEST_CASE("results as a folder: not in the session, a closed tab comes back") {
    Fixture f;
    f.browser.open_tab(f.a, true);
    REQUIRE(f.settle());
    f.results("shot");
    CHECK(f.browser.state().tabs.size() == 1);
    CHECK(f.browser.state().tabs.front().folder == f.a);
    f.browser.close_tab(1);
    REQUIRE(f.browser.tab_count() == 1);
    f.browser.reopen_tab();
    REQUIRE(run_until(f.loop, [&f] { return f.browser.tab_count() == 2; }));
    REQUIRE(f.settle());
    CHECK(f.folder()->is_search());
    CHECK(f.names().size() == 3);
}

TEST_CASE("results as a folder: Copy Path takes the selected files' real paths") {
    Fixture f;
    std::string copied;
    f.browser.set_system_clipboard({.offer =
                                        [&copied](const auto& formats) {
                                            for (const auto& format : formats) {
                                                copied = format.second;
                                            }
                                        },
                                    .clear = {},
                                    .owned = {},
                                    .generation = {},
                                    .types = {},
                                    .read = {}});
    f.results("shot");
    f.folder()->select_name(std::string{kAlbumShot});
    f.browser.copy_path();
    CHECK(copied == (f.a / kAlbumShot).string());

    // Ctrl+click on the only one selected: the cursor is still on it.
    f.folder()->move_cursor(0, nordend::views::SelectMode::toggle);
    REQUIRE(f.folder()->selected_count() == 0);
    copied.clear();
    f.browser.copy_path();
    CHECK(copied == (f.a / kAlbumShot).string());
}

TEST_CASE("results as a folder: a file replaced in a merge with others skipped shows anew") {
    Fixture f;
    write_file(f.dir.path / "from" / "photos" / "shot.orf", "a longer text");
    write_file(f.dir.path / "from" / "photos" / "two.txt");
    write_file(f.a / "photos" / "two.txt");
    f.results("shot");
    const std::shared_ptr<Folder> results = f.folder();
    f.browser.open_in_other_pane(f.dir.path / "from");
    f.browser.switch_pane();
    REQUIRE(f.settle());
    f.folder()->select_name("photos");
    f.browser.take_selection(false);
    f.browser.open(f.a);
    REQUIRE(f.settle());
    f.browser.paste();
    for (const auto answer : std::to_array<xkb_keysym_t>({XKB_KEY_r, XKB_KEY_r, XKB_KEY_s})) {
        REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));
        f.press(key(answer));
    }
    REQUIRE(f.settle());
    CHECK(run_until(f.loop, [&] {
        return std::ranges::any_of(results->entries(), [](const Entry& entry) {
            return entry.name == "photos/shot.orf" && entry.size == 13;
        });
    }));
}
