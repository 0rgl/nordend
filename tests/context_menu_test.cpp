#include "nordend/views/context_menu.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::ContextMenu;
using nordend::views::Folder;
using nordend::views::MenuItem;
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

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

MenuItem item(std::string id, bool enabled = true, std::function<void()> action = nullptr) {
    MenuItem out;
    out.label = id;
    out.id = std::move(id);
    out.enabled = enabled;
    out.action = std::move(action);
    return out;
}

// The ids of the menu's items, and which can be chosen ("-paste": shown, not usable).
Names ids(const std::vector<MenuItem>& items) {
    Names out;
    for (const MenuItem& entry : items) {
        out.push_back(entry.enabled ? entry.id : "-" + entry.id);
    }
    return out;
}

// photos/{a.txt, b.txt, P1.ORF, P1.ORF.xmp, sub/}, shown in the details.
struct Fixture {
    TempDir dir;
    fs::path photos = dir.path / "photos";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    // What "Open With" was asked and did.
    std::vector<Browser::AppChoice> apps{
        {.id = "viewer.desktop", .name = "Viewer", .is_default = true},
        {.id = "editor.desktop", .name = "Editor"}};
    std::string asked_type;
    std::string opened_with;
    Names opened;
    std::vector<fs::path> terminals;  // where F4 and "Open in Terminal" opened one

    Fixture() {
        fs::create_directories(photos / "sub");
        for (const char* name : {"a.txt", "b.txt", "P1.ORF", "P1.ORF.xmp"}) {
            std::ofstream{photos / name} << name;
        }
        browser.set_home_trash(dir.path / "Trash");
        browser.set_templates_dir(dir.path / "templates");
        browser.set_open_with_handlers(
            [this](const fs::path& /*directory*/, const nordend::fs::Entry& entry,
                   const std::function<void(Browser::AppChoices)>& done) {
                asked_type = entry.name;
                done({.mime = "text/plain", .apps = apps});
            },
            [this](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& files,
                   std::string app_id) {
                opened_with = std::move(app_id);
                opened.clear();
                for (const nordend::fs::Entry& file : files) {
                    opened.push_back(file.name);
                }
            });
        browser.set_terminal_handler(
            [this](const fs::path& directory) { terminals.push_back(directory); });
        browser.open(photos);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    std::shared_ptr<Folder> folder() { return browser.details().folder(); }

    ContextMenu& menu() { return browser.context_menu(); }

    void select(const Names& names) {
        folder()->set_cursor(std::nullopt);
        for (const std::string& name : names) {
            const auto& entries = folder()->entries();
            const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
            REQUIRE(it != entries.end());
            folder()->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                                 nordend::views::SelectMode::toggle);
        }
    }

    // Down until the item called id is highlighted, then Enter.
    void choose(const std::string& id) {
        for (std::size_t i = 0; i < 20; ++i) {
            const std::optional<std::size_t> at = menu().highlighted();
            if (at && menu().items()[*at].id == id) {
                CHECK(press(key(XKB_KEY_Return)));
                return;
            }
            press(key(XKB_KEY_Down));
        }
        FAIL("no item " << id);
    }
};

}  // namespace

TEST_CASE("context menu: the keyboard moves over what can be chosen, in and out of a submenu") {
    ContextMenu menu{[] {}};
    int ran = 0;
    MenuItem with = item("with");
    with.submenu = true;
    with.children = {item("first", true, [&ran] { ran = 1; }), item("off", false),
                     item("last", true, [&ran] { ran = 3; })};
    MenuItem later = item("later");
    later.submenu = true;
    later.empty_text = "Looking…";
    menu.open(10, 10, {item("open", true, [&ran] { ran = 10; }), item("paste", false), with, later},
              true);
    REQUIRE(menu.is_open());
    CHECK(menu.highlighted() == 0);  // from the keyboard: the first, at once
    CHECK(menu.key(key(XKB_KEY_Down)));
    CHECK(menu.highlighted() == 2);  // over Paste, which cannot be chosen
    CHECK(menu.key(key(XKB_KEY_Up)));
    CHECK(menu.highlighted() == 0);
    CHECK(menu.key(key(XKB_KEY_Up)));
    CHECK(menu.highlighted() == 3);  // wraps
    CHECK(menu.key(key(XKB_KEY_Home)));
    CHECK(menu.highlighted() == 0);
    CHECK(menu.key(key(XKB_KEY_q)));  // every key is the menu's: nothing happens
    CHECK(menu.is_open());

    // Right opens the submenu, its first item highlighted; Down skips the disabled one.
    CHECK(menu.key(key(XKB_KEY_Down)));
    CHECK(menu.key(key(XKB_KEY_Right)));
    CHECK(menu.submenu_open());
    CHECK(menu.sub_highlighted() == 0);
    CHECK(menu.key(key(XKB_KEY_Down)));
    CHECK(menu.sub_highlighted() == 2);
    CHECK(menu.key(key(XKB_KEY_Left)));  // back out
    CHECK_FALSE(menu.submenu_open());
    CHECK(menu.highlighted() == 2);
    CHECK(menu.key(key(XKB_KEY_Return)));  // Enter on a submenu opens it
    CHECK(menu.submenu_open());
    CHECK(menu.key(key(XKB_KEY_Escape)));  // Escape: out of the submenu first
    CHECK(menu.is_open());
    CHECK_FALSE(menu.submenu_open());

    // A submenu filled later: the keyboard waiting in it lands on its first item.
    CHECK(menu.key(key(XKB_KEY_Down)));
    CHECK(menu.key(key(XKB_KEY_Right)));
    CHECK(menu.submenu_open());
    CHECK_FALSE(menu.sub_highlighted().has_value());
    menu.set_submenu("later", {item("found", true, [&ran] { ran = 4; })});
    CHECK(menu.sub_highlighted() == 0);
    CHECK(menu.key(key(XKB_KEY_Return)));
    CHECK(ran == 4);
    CHECK_FALSE(menu.is_open());  // closed before the action ran

    // Escape closes; Enter runs an item.
    menu.open(10, 10, {item("open", true, [&ran] { ran = 10; })}, true);
    CHECK(menu.key(key(XKB_KEY_Escape)));
    CHECK_FALSE(menu.is_open());
    menu.open(10, 10, {item("open", true, [&ran] { ran = 10; })}, true);
    CHECK(menu.key(key(XKB_KEY_Return)));
    CHECK(ran == 10);

    // A click before it was ever drawn lands outside: it closes, nothing runs.
    ran = 0;
    menu.open(10, 10, {item("open", true, [&ran] { ran = 10; })}, false);
    CHECK_FALSE(menu.highlighted().has_value());  // by the pointer: nothing highlighted yet
    nordend::ui::PointerEvent click;
    click.kind = nordend::ui::PointerEvent::Kind::press;
    click.button = nordend::ui::PointerButton::left;
    CHECK(menu.pointer(click));
    CHECK_FALSE(menu.is_open());
    CHECK(ran == 0);
}

TEST_CASE("context menu: the items for one entry, several, empty space; paste once taken") {
    Fixture f;
    // One file: everything, Rename too; nothing taken yet, so no Paste.
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().is_open());
    CHECK(ids(f.menu().items()) == Names{"open", "open_with", "compress_zip", "compress_tar",
                                         "copy", "cut", "-paste", "new_folder_with_selection",
                                         "create_link", "rename", "batch_rename", "trash", "erase",
                                         "sort"});
    CHECK(f.menu().items()[4].keys == "Ctrl+C");  // from the shortcuts table
    CHECK(f.menu().items()[9].keys == "F2");
    CHECK(f.menu().items()[10].keys == "Shift+F2");
    CHECK(f.menu().items()[11].keys == "Delete");
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.menu().is_open());

    // Several: the same. A folder: Open With and a terminal too.
    f.select({"a.txt", "b.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(ids(f.menu().items()) == Names{"open", "open_with", "compress_zip", "compress_tar",
                                         "copy", "cut", "-paste", "new_folder_with_selection",
                                         "create_link", "rename", "batch_rename", "trash", "erase",
                                         "sort"});
    f.menu().close();
    f.select({"sub"});
    CHECK(f.press(key(XKB_KEY_F10, {.shift = true})));
    CHECK(ids(f.menu().items()) == Names{"open", "open_with", "open_tab", "open_other_pane",
                                         "open_terminal", "add_bookmark", "disk_usage",
                                         "compress_zip", "compress_tar", "copy", "cut", "-paste",
                                         "new_folder_with_selection", "create_link", "rename",
                                         "batch_rename", "trash", "erase", "sort"});

    // Copy from the menu; then Paste can be chosen, here and on empty space.
    f.choose("copy");
    CHECK_FALSE(f.menu().is_open());
    CHECK(f.browser.status_bar().message() == "Ctrl+V copies “sub” where you want them");
    f.select({});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(ids(f.menu().items()) == Names{"new_folder", "new_file", "paste", "add_bookmark",
                                         "open_terminal", "copy_path", "disk_usage", "sort"});
    REQUIRE(f.settle());  // the templates looked for: none
    CHECK(ids(f.menu().items()[1].children) == Names{"empty_file"});
    CHECK(f.menu().items()[1].children[0].keys == "Ctrl+Alt+N");
}

TEST_CASE("context menu: config.toml's actions where they fit, grouped, run on the selection") {
    Fixture f;
    using Action = nordend::core::Config::Action;
    const auto action = [](std::string name, std::vector<std::string> patterns) {
        Action made;
        made.name = std::move(name);
        made.exec = {"tool"};
        made.patterns = std::move(patterns);
        return made;
    };
    Action text = action("Edit Text", {"*.TXT"});
    Action raw = action("Develop", {"*.orf"});
    Action zip = action("Add to ZIP", {});
    zip.submenu = "Archive";
    zip.folders = true;
    Action seven = action("Add to 7Z", {});
    seven.submenu = "Archive";
    seven.folders = true;
    Action here = action("Shell Here", {"nothing"});
    here.background = true;
    std::vector<std::pair<std::string, Names>> ran;
    std::vector<fs::path> where;
    f.browser.set_actions(
        {text, zip, raw, seven, here},
        [&](const Action& chosen, const std::vector<fs::path>& files, const fs::path& directory) {
            Names names;
            for (const fs::path& file : files) {
                names.push_back(file.filename().string());
            }
            ran.emplace_back(chosen.name, names);
            where.push_back(directory);
        });

    // Two text files: their action and the group, after a line, before Compress and Copy.
    f.select({"a.txt", "b.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(ids(f.menu().items()) == Names{"open", "open_with", "action:0", "actions:Archive",
                                         "compress_zip", "compress_tar", "copy", "cut", "-paste",
                                         "new_folder_with_selection", "create_link", "rename",
                                         "batch_rename", "trash", "erase", "sort"});
    CHECK(f.menu().items()[2].separator);
    CHECK(f.menu().items()[2].label == "Edit Text");
    const MenuItem& group = f.menu().items()[3];
    CHECK(group.submenu);
    CHECK(group.label == "Archive");
    CHECK(ids(group.children) == Names{"action:1", "action:3"});
    f.choose("action:0");
    REQUIRE(ran.size() == 1);
    CHECK(ran[0] == std::pair<std::string, Names>{"Edit Text", {"a.txt", "b.txt"}});
    CHECK(where[0] == f.photos);

    // A mixed selection: only what fits every entry. A folder: the group alone.
    f.select({"a.txt", "P1.ORF"});
    f.browser.open_menu(100, 100, false);
    CHECK(ids(f.menu().items())[2] == "actions:Archive");
    f.menu().close();
    f.select({"sub"});
    f.browser.open_menu(100, 100, false);
    CHECK(std::ranges::count(ids(f.menu().items()), "actions:Archive") == 1);
    CHECK(std::ranges::count(ids(f.menu().items()), "action:0") == 0);
    f.menu().close();

    // The empty space: the background ones, run on the folder shown.
    f.select({});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(ids(f.menu().items()) == Names{"new_folder", "new_file", "-paste", "add_bookmark",
                                         "open_terminal", "copy_path", "disk_usage", "action:4",
                                         "sort"});
    f.choose("action:4");
    REQUIRE(ran.size() == 2);
    CHECK(ran[1] == std::pair<std::string, Names>{"Shell Here", {"photos"}});

    // Taken away (config.toml changed): the menu is as before.
    f.browser.set_actions({}, nullptr);
    f.select({"a.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(ids(f.menu().items()) == Names{"open", "open_with", "compress_zip", "compress_tar",
                                         "copy", "cut", "-paste", "new_folder_with_selection",
                                         "create_link", "rename", "batch_rename", "trash", "erase",
                                         "sort"});
}

TEST_CASE("context menu: the user's scripts in a Scripts submenu, on the selection and the space") {
    Fixture f;
    std::vector<std::pair<std::string, Names>> ran;
    std::vector<fs::path> where;
    f.browser.set_scripts({{.label = "Photos › crop", .path = "/s/Photos/crop"},
                           {.label = "resize", .path = "/s/resize"}},
                          [&](const nordend::fs::Script& script, const std::vector<fs::path>& files,
                              const fs::path& directory) {
                              Names names;
                              for (const fs::path& file : files) {
                                  names.push_back(file.filename().string());
                              }
                              ran.emplace_back(script.label, names);
                              where.push_back(directory);
                          });

    // On the selection: after a line, the scripts by their labels, run on the selected files.
    f.select({"a.txt", "b.txt"});
    f.browser.open_menu(100, 100, false);
    const auto found = std::ranges::find(f.menu().items(), "scripts", &MenuItem::id);
    REQUIRE(found != f.menu().items().end());
    CHECK(found->submenu);
    CHECK(found->separator);
    CHECK(found->label == "Scripts");
    CHECK(ids(found->children) == Names{"script:0", "script:1"});
    CHECK(found->children[0].label == "Photos › crop");
    const std::function<void()> resize = found->children[1].action;
    f.menu().close();
    resize();
    REQUIRE(ran.size() == 1);
    CHECK(ran[0] == std::pair<std::string, Names>{"resize", {"a.txt", "b.txt"}});
    CHECK(where[0] == f.photos);

    // On the empty space: there too, with nothing selected (as in Nautilus).
    f.select({});
    CHECK(f.press(key(XKB_KEY_Menu)));
    const auto space = std::ranges::find(f.menu().items(), "scripts", &MenuItem::id);
    REQUIRE(space != f.menu().items().end());
    const std::function<void()> crop = space->children[0].action;
    f.menu().close();
    crop();
    REQUIRE(ran.size() == 2);
    CHECK(ran[1] == std::pair<std::string, Names>{"Photos › crop", {}});
    CHECK(where[1] == f.photos);

    // None (no folder, or taken away): no submenu.
    f.browser.set_scripts({}, nullptr);
    f.select({"a.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(std::ranges::count(ids(f.menu().items()), "scripts") == 0);
}

TEST_CASE("context menu: Sort By sorts every view, and the folders they open later") {
    Fixture f;
    // Sizes 1, 30, 200 and 5000 bytes; "sub" stays first, folders before files.
    std::ofstream{f.photos / "a.txt"} << std::string(5000, 'a');
    std::ofstream{f.photos / "b.txt"} << std::string(1, 'b');
    std::ofstream{f.photos / "P1.ORF"} << std::string(200, 'p');
    std::ofstream{f.photos / "P1.ORF.xmp"} << std::string(30, 'x');
    fs::create_directories(f.photos / "sub" / "deeper");
    std::ofstream{f.photos / "sub" / "big"} << std::string(900, 'g');
    std::ofstream{f.photos / "sub" / "small"} << "s";
    f.browser.set_mode(Browser::Mode::grid);
    REQUIRE(run_until(f.loop, [&f] {
        const auto& entries = f.browser.grid().folder()->entries();
        const auto a = std::ranges::find(entries, "a.txt", &nordend::fs::Entry::name);
        return a != entries.end() && a->size == 5000;
    }));
    const auto names = [](const Folder& folder) {
        Names out;
        for (const nordend::fs::Entry& entry : folder.entries()) {
            out.push_back(entry.name);
        }
        return out;
    };
    CHECK(names(*f.browser.grid().folder()) ==
          Names{"sub", "a.txt", "b.txt", "P1.ORF", "P1.ORF.xmp"});

    // The menu: a submenu with a dot on the order in use, on empty space and on an entry.
    f.select({});
    f.browser.open_menu(100, 100, false);
    const MenuItem& sort = f.menu().items().back();
    REQUIRE(sort.id == "sort");
    CHECK(sort.submenu);
    CHECK(ids(sort.children) == Names{"sort:name", "sort:size", "sort:modified", "sort:type",
                                      "sort:ascending", "sort:descending"});
    const auto checked = [](const MenuItem& submenu) {
        Names out;
        for (const MenuItem& item : submenu.children) {
            CHECK(item.radio);
            if (item.checked) {
                out.push_back(item.id);
            }
        }
        return out;
    };
    CHECK(checked(sort) == Names{"sort:name", "sort:ascending"});

    // Size, then Descending: the grid's folder follows, largest first.
    f.choose("sort");
    CHECK(f.press(key(XKB_KEY_Right)));  // into the submenu, on Name
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));  // Size
    CHECK_FALSE(f.menu().is_open());
    CHECK(names(*f.browser.grid().folder()) ==
          Names{"sub", "b.txt", "P1.ORF.xmp", "P1.ORF", "a.txt"});
    f.select({"a.txt"});
    f.browser.open_menu(100, 100, false);
    CHECK(checked(f.menu().items().back()) == Names{"sort:size", "sort:ascending"});
    f.menu().items().back().children.back().action();  // Descending
    f.menu().close();
    CHECK(names(*f.browser.grid().folder()) ==
          Names{"sub", "a.txt", "P1.ORF", "P1.ORF.xmp", "b.txt"});
    CHECK(f.browser.state().sort_key == nordend::fs::SortKey::size);
    CHECK(f.browser.state().sort_descending);

    // A folder opened afterwards, in the columns, is sorted so too; the details show it.
    f.browser.open(f.photos / "sub");
    f.browser.set_mode(Browser::Mode::columns);
    REQUIRE(f.settle());
    REQUIRE(run_until(
        f.loop, [&f] { return f.browser.columns().focused_folder()->entries().size() == 3; }));
    CHECK(names(*f.browser.columns().focused_folder()) == Names{"deeper", "big", "small"});
    CHECK(f.browser.details().order().key == nordend::fs::SortKey::size);

    // A click on a title of the details sorts the other views too.
    f.browser.set_mode(Browser::Mode::details);
    f.browser.details().sort_by(nordend::views::DetailsView::Field::name);  // name, ascending
    f.browser.set_mode(Browser::Mode::grid);
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    CHECK(names(*f.browser.grid().folder()) ==
          Names{"sub", "a.txt", "b.txt", "P1.ORF", "P1.ORF.xmp"});
}

TEST_CASE("context menu: Open With lists the applications and opens the selection with one") {
    Fixture f;
    f.select({"sub", "b.txt", "a.txt"});  // the cursor on a.txt
    REQUIRE(f.folder()->cursor_entry() != nullptr);
    const std::string cursor = f.folder()->cursor_entry()->name;
    REQUIRE(cursor == "a.txt");
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(f.asked_type == cursor);  // the applications of the cursor's file
    const MenuItem& with = f.menu().items()[1];
    REQUIRE(with.id == "open_with");
    REQUIRE(with.children.size() == 2);
    CHECK(with.children[0].label == "Viewer (default)");
    CHECK(with.children[1].label == "Editor");
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Right)));
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK(f.opened_with == "editor.desktop");
    std::ranges::sort(f.opened);
    CHECK(f.opened == Names{"a.txt", "b.txt"});  // the files; folders are not opened

    // No applications: a dimmed line says so.
    f.apps.clear();
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().items()[1].children.size() == 1);
    CHECK(f.menu().items()[1].children[0].label == "No applications");
    CHECK_FALSE(f.menu().items()[1].children[0].enabled);
}

TEST_CASE("context menu: F4 and Open in Terminal: the cursor's folder, else the one shown") {
    Fixture f;
    f.select({"sub"});
    CHECK(f.press(key(XKB_KEY_F4)));
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_F4)));
    CHECK(f.terminals == std::vector<fs::path>{f.photos / "sub", f.photos});

    f.select({"sub"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(f.menu().items().at(4).keys == "F4");
    f.choose("open_terminal");
    f.select({});
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("open_terminal");
    CHECK(f.terminals ==
          std::vector<fs::path>{f.photos / "sub", f.photos, f.photos / "sub", f.photos});

    // A folder opens with a chosen application; the files selected with it are left out.
    f.select({"a.txt", "sub"});  // the cursor on sub
    REQUIRE(f.folder()->cursor_entry() != nullptr);
    REQUIRE(f.folder()->cursor_entry()->name == "sub");
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(f.asked_type == "sub");
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Right)));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK(f.opened_with == "viewer.desktop");
    CHECK(f.opened == Names{"sub"});
}

TEST_CASE("context menu: Move to Trash and Rename from the menu do what their keys do") {
    Fixture f;
    f.select({"P1.ORF"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("trash");
    REQUIRE(f.settle());
    CHECK(fs::exists(f.dir.path / "Trash" / "files" / "P1.ORF.xmp"));
    CHECK_FALSE(fs::exists(f.photos / "P1.ORF"));

    REQUIRE(run_until(f.loop, [&] { return f.folder()->cursor_entry() != nullptr; }));
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("rename");
    CHECK(f.browser.name_editor().active());
}

TEST_CASE("context menu: Create Link makes a link next to each item, and selects them") {
    Fixture f;
    f.select({"a.txt", "sub"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("create_link");
    REQUIRE(f.settle());
    CHECK(fs::read_symlink(f.photos / "Link to a.txt") == f.photos / "a.txt");
    CHECK(fs::read_symlink(f.photos / "Link to sub") == f.photos / "sub");
    REQUIRE(run_until(f.loop, [&] {
        Names selected = f.folder()->selected_names();
        std::ranges::sort(selected);
        return selected == Names{"Link to a.txt", "Link to sub"};
    }));
}

TEST_CASE("context menu: New File, empty or from a template, never over an existing file") {
    Fixture f;
    const fs::path templates = f.dir.path / "templates";
    fs::create_directories(templates / "folder");
    std::ofstream{templates / "Letter.txt"} << "Dear,";
    chmod((templates / "Letter.txt").c_str(), 0640);
    std::ofstream{templates / ".hidden"} << "x";
    std::ofstream{templates / "Notes.md~"} << "x";
    CHECK(nordend::fs::templates_in(templates) == Names{"Letter.txt"});

    f.select({});
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.settle());
    CHECK(ids(f.menu().items()[1].children) == Names{"empty_file", "template:Letter.txt"});
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Right)));
    CHECK(f.press(key(XKB_KEY_Return)));  // Empty File
    REQUIRE(f.settle());
    CHECK(fs::is_regular_file(f.photos / "New File"));
    CHECK(fs::file_size(f.photos / "New File") == 0);
    REQUIRE(run_until(f.loop, [&] { return f.browser.name_editor().active(); }));
    f.browser.name_editor().cancel();

    for (int i = 0; i < 2; ++i) {
        f.select({});
        CHECK(f.press(key(XKB_KEY_Menu)));
        REQUIRE(f.settle());
        CHECK(f.press(key(XKB_KEY_Down)));
        CHECK(f.press(key(XKB_KEY_Right)));
        CHECK(f.press(key(XKB_KEY_Down)));
        CHECK(f.press(key(XKB_KEY_Return)));  // Letter.txt
        REQUIRE(f.settle());
        f.browser.name_editor().cancel();
    }
    CHECK(read_file(f.photos / "Letter.txt") == "Dear,");
    CHECK(read_file(f.photos / "Letter 2.txt") == "Dear,");
    CHECK((fs::status(f.photos / "Letter 2.txt").permissions() & fs::perms::all) ==
          (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read));
}

TEST_CASE("new file: numbered names, a template's contents, nothing left on failure") {
    const TempDir dir;
    std::ofstream{dir.path / "New File"} << "old";
    const nordend::fs::MadeFile empty = nordend::fs::make_file(dir.path, "New File");
    CHECK(empty.name == "New File 2");
    CHECK(read_file(dir.path / "New File") == "old");
    CHECK(nordend::fs::make_file(dir.path, "a.tar.gz").name == "a.tar.gz");
    CHECK(nordend::fs::make_file(dir.path, "a.tar.gz").name == "a 2.tar.gz");
    const nordend::fs::MadeFile missing =
        nordend::fs::make_file(dir.path, "x.txt", dir.path / "no template");
    CHECK(missing.error == std::errc::no_such_file_or_directory);
    CHECK_FALSE(fs::exists(dir.path / "x.txt"));
}

TEST_CASE("new file: onto a gvfs mount writes through a temporary name and checks size") {
    const TempDir dir;
    const fs::path out = dir.path / "gvfs";
    fs::create_directories(out);
    struct stat out_info{};
    REQUIRE(::stat(out.c_str(), &out_info) == 0);
    const TempDir elsewhere;
    const fs::path table = elsewhere.path / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n",
                                        major(out_info.st_dev), minor(out_info.st_dev),
                                        fs::canonical(out).string());

    const fs::path tpl = dir.path / "Letter.txt";
    std::ofstream{tpl} << "Dear,";
    ::chmod(tpl.c_str(), 0640);

    const nordend::fs::MadeFile first = nordend::fs::make_file(out, "Letter.txt", tpl, table);
    CHECK_FALSE(first.error);
    CHECK(first.name == "Letter.txt");
    CHECK(read_file(out / "Letter.txt") == "Dear,");
    const nordend::fs::MadeFile second = nordend::fs::make_file(out, "Letter.txt", tpl, table);
    CHECK_FALSE(second.error);
    CHECK(second.name == "Letter 2.txt");
    CHECK(read_file(out / "Letter 2.txt") == "Dear,");

    // Pipe as template: pause mid-copy to observe the temporary file and simulate server refusal.
    std::array<int, 2> fds{-1, -1};
    REQUIRE(::pipe2(fds.data(), O_CLOEXEC) == 0);
    const fs::path pipe_path = std::format("/proc/self/fd/{}", fds[0]);
    nordend::fs::MadeFile refused;
    std::thread writer{
        [&] { refused = nordend::fs::make_file(out, "Drop.txt", pipe_path, table); }};
    REQUIRE(::write(fds[1], "Dear,", 5) == 5);
    fs::path temp;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (temp.empty() && std::chrono::steady_clock::now() < deadline) {
        std::error_code ignored;
        for (const fs::directory_entry& entry : fs::directory_iterator{out, ignored}) {
            if (entry.path().filename().string().starts_with(".nordend-part-")) {
                temp = entry.path();
                break;
            }
        }
        if (temp.empty()) {
            std::this_thread::sleep_for(2ms);
        }
    }
    CHECK_FALSE(temp.empty());
    CHECK_FALSE(fs::exists(out / "Drop.txt"));
    if (!temp.empty()) {
        std::error_code ignored;
        fs::remove(temp, ignored);
    }
    ::close(fds[1]);
    writer.join();
    ::close(fds[0]);
    CHECK(refused.name.empty());
    CHECK(refused.error);
    CHECK_FALSE(fs::exists(out / "Drop.txt"));

    // Pipe as template: truncate temporary file to simulate silent truncation after rename.
    std::array<int, 2> cut_fds{-1, -1};
    REQUIRE(::pipe2(cut_fds.data(), O_CLOEXEC) == 0);
    const fs::path cut_pipe = std::format("/proc/self/fd/{}", cut_fds[0]);
    nordend::fs::MadeFile truncated;
    std::thread cut_writer{
        [&] { truncated = nordend::fs::make_file(out, "Short.txt", cut_pipe, table); }};
    REQUIRE(::write(cut_fds[1], "Dear,", 5) == 5);
    fs::path cut_temp;
    const auto cut_deadline = std::chrono::steady_clock::now() + 2s;
    while (cut_temp.empty() && std::chrono::steady_clock::now() < cut_deadline) {
        std::error_code ignored;
        for (const fs::directory_entry& entry : fs::directory_iterator{out, ignored}) {
            std::error_code size_error;
            if (entry.path().filename().string().starts_with(".nordend-part-") &&
                entry.file_size(size_error) == 5 && !size_error) {
                cut_temp = entry.path();
                break;
            }
        }
        if (cut_temp.empty()) {
            std::this_thread::sleep_for(2ms);
        }
    }
    CHECK_FALSE(cut_temp.empty());
    if (!cut_temp.empty()) {
        [[maybe_unused]] const int cut = ::truncate(cut_temp.c_str(), 1);
    }
    ::close(cut_fds[1]);
    cut_writer.join();
    ::close(cut_fds[0]);
    CHECK(truncated.name.empty());
    CHECK(truncated.error == std::errc::io_error);
    CHECK_FALSE(fs::exists(out / "Short.txt"));

    // Pipe as template: size reported as 0 after rename reports an error but keeps the file.
    std::array<int, 2> zero_fds{-1, -1};
    REQUIRE(::pipe2(zero_fds.data(), O_CLOEXEC) == 0);
    const fs::path zero_pipe = std::format("/proc/self/fd/{}", zero_fds[0]);
    nordend::fs::MadeFile unverifiable;
    std::thread zero_writer{
        [&] { unverifiable = nordend::fs::make_file(out, "Zero.txt", zero_pipe, table); }};
    REQUIRE(::write(zero_fds[1], "Dear,", 5) == 5);
    fs::path zero_temp;
    const auto zero_deadline = std::chrono::steady_clock::now() + 2s;
    while (zero_temp.empty() && std::chrono::steady_clock::now() < zero_deadline) {
        std::error_code ignored;
        for (const fs::directory_entry& entry : fs::directory_iterator{out, ignored}) {
            std::error_code size_error;
            if (entry.path().filename().string().starts_with(".nordend-part-") &&
                entry.file_size(size_error) == 5 && !size_error) {
                zero_temp = entry.path();
                break;
            }
        }
        if (zero_temp.empty()) {
            std::this_thread::sleep_for(2ms);
        }
    }
    CHECK_FALSE(zero_temp.empty());
    if (!zero_temp.empty()) {
        [[maybe_unused]] const int cut = ::truncate(zero_temp.c_str(), 0);
    }
    ::close(zero_fds[1]);
    zero_writer.join();
    ::close(zero_fds[0]);
    CHECK(unverifiable.name.empty());
    CHECK(unverifiable.error == std::errc::io_error);
    CHECK(unverifiable.problem ==
          "Zero.txt: size reported as 0; could not verify the written file");
    CHECK(fs::exists(out / "Zero.txt"));
}

TEST_CASE("new file: the templates folder, as the user dirs say") {
    const TempDir dir;
    nordend::fs::PlaceSources sources{.home = dir.path / "home",
                                      .config_home = dir.path / "config"};
    fs::create_directories(sources.home / "Templates");
    fs::create_directories(sources.home / "Modelli");
    fs::create_directories(sources.config_home);
    CHECK(nordend::fs::templates_dir(sources) == sources.home / "Templates");  // no user-dirs
    std::ofstream{sources.config_home / "user-dirs.dirs"}
        << "XDG_PICTURES_DIR=\"$HOME/Pictures\"\n";
    CHECK(nordend::fs::templates_dir(sources).empty());  // the file says nothing about it
    std::ofstream{sources.config_home / "user-dirs.dirs"}
        << "XDG_TEMPLATES_DIR=\"$HOME/Modelli\"\n";
    CHECK(nordend::fs::templates_dir(sources) == sources.home / "Modelli");
    std::ofstream{sources.config_home / "user-dirs.dirs"} << "XDG_TEMPLATES_DIR=\"$HOME/Nope\"\n";
    CHECK(nordend::fs::templates_dir(sources).empty());  // not there
}

TEST_CASE(
    "context menu: Allow Running as Program, Stop, undone and redone; only where it means "
    "something") {
    Fixture f;
    const fs::path app = f.photos / "Tool.AppImage";
    std::ofstream{app} << "x";
    ::chmod(app.c_str(), 0644);
    const auto mode = [&app] {
        struct stat info{};
        REQUIRE(::stat(app.c_str(), &info) == 0);
        return info.st_mode & 07777U;
    };
    const auto listed_mode = [&f] {
        for (const nordend::fs::Entry& entry : f.folder()->entries()) {
            if (entry.name == "Tool.AppImage") {
                return static_cast<unsigned>(entry.mode);
            }
        }
        return 0U;
    };
    REQUIRE(run_until(f.loop, [&] { return listed_mode() == 0644; }));
    const auto label = [&f](const std::string& id) {
        for (const MenuItem& item : f.menu().items()) {
            if (item.id == id) {
                return item.label;
            }
        }
        return std::string{};
    };

    // An AppImage that may not run: "Allow".
    f.select({"Tool.AppImage"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(label("running") == "Allow Running as Program");
    f.choose("running");
    REQUIRE(run_until(f.loop, [&] { return listed_mode() == 0744; }));
    CHECK(mode() == 0744U);
    CHECK(f.browser.status_bar().message() == "“Tool.AppImage” can run as a program");
    const auto entry = [&f](const std::string& name) {
        const auto& entries = f.folder()->entries();
        const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        return *it;
    };
    CHECK(f.folder()->runs_as_program(entry("Tool.AppImage")));  // the dot on its icon

    // Now it may: "Stop"; undone and redone with the keys.
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(label("running") == "Stop Running as Program");
    f.menu().close();
    CHECK(f.press(key(XKB_KEY_z, {.ctrl = true})));
    REQUIRE(run_until(f.loop, [&] { return listed_mode() == 0644; }));
    CHECK(f.browser.status_bar().message() ==
          "Undone: “Tool.AppImage” can no longer run as a program");
    CHECK(f.press(key(XKB_KEY_Z, {.ctrl = true, .shift = true})));
    REQUIRE(run_until(f.loop, [&] { return listed_mode() == 0744; }));
    CHECK(f.browser.status_bar().message() == "Redone: “Tool.AppImage” can run as a program");

    // A text file: not offered; one that may run (copied from a FAT stick): "Stop" is.
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(label("running").empty());
    f.menu().close();
    ::chmod((f.photos / "a.txt").c_str(), 0755);
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.folder()->entries();
        const auto it = std::ranges::find(entries, "a.txt", &nordend::fs::Entry::name);
        return it != entries.end() && it->mode == 0755;
    }));
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(label("running") == "Stop Running as Program");
    f.menu().close();
    CHECK_FALSE(f.folder()->runs_as_program(entry("a.txt")));  // text: no dot, even with its bit
    CHECK(f.folder()->type_runs(entry("Tool.AppImage")));
    CHECK_FALSE(f.folder()->type_runs(entry("sub")));

    // With a folder among them: never.
    f.select({"Tool.AppImage", "sub"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(label("running").empty());
    f.menu().close();
}

TEST_CASE("ask to run: the card names the program, and only Allow and Run lets it run") {
    Fixture f;
    int allowed = 0;
    f.browser.ask_to_run(f.photos / "Tool.AppImage", [&allowed] { ++allowed; });
    REQUIRE(f.browser.confirm_dialog().is_open());
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    CHECK(allowed == 0);
    f.browser.ask_to_run(f.photos / "Tool.AppImage", [&allowed] { ++allowed; });
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK(allowed == 1);
}

TEST_CASE("context menu and palette: Compress and Create Link are hidden in a read-only folder") {
    if (::geteuid() == 0) {
        return;  // root can write to 0555 directories
    }
    Fixture f;
    const fs::path locked = f.dir.path / "locked";
    fs::create_directories(locked);
    std::ofstream{locked / "a.txt"} << "a";
    REQUIRE(::chmod(locked.c_str(), 0555) == 0);

    struct Restore {
        fs::path path;

        explicit Restore(fs::path p) : path{std::move(p)} {}

        Restore(const Restore&) = delete;
        Restore& operator=(const Restore&) = delete;
        Restore(Restore&&) = delete;
        Restore& operator=(Restore&&) = delete;

        ~Restore() { static_cast<void>(::chmod(path.c_str(), 0755)); }
    } const restore{locked};

    f.browser.open(locked);
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->model().loading(); }));
    CHECK_FALSE(f.folder()->is_writable());

    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().is_open());
    const Names ro_items = ids(f.menu().items());
    CHECK(std::ranges::find(ro_items, "compress_zip") == ro_items.end());
    CHECK(std::ranges::find(ro_items, "compress_tar") == ro_items.end());
    CHECK(std::ranges::find(ro_items, "new_folder_with_selection") == ro_items.end());
    CHECK(std::ranges::find(ro_items, "create_link") == ro_items.end());
    f.menu().close();

    // Command palette hides Create Link and New Folder with Selection too.
    CHECK(f.press(key(XKB_KEY_k, {.ctrl = true})));
    REQUIRE(f.browser.command_palette().is_open());
    const auto has_palette_id = [&f](std::string_view id) {
        return std::ranges::any_of(f.browser.command_palette().items(),
                                   [id](const auto& entry) { return entry.id == id; });
    };
    CHECK_FALSE(has_palette_id("command:create_link"));
    CHECK_FALSE(has_palette_id("command:new_folder_with_selection"));
    CHECK(f.press(key(XKB_KEY_Escape)));

    // Making the folder writable updates is_writable() through inotify and brings them back.
    REQUIRE(::chmod(locked.c_str(), 0755) == 0);
    REQUIRE(run_until(f.loop, [&f] { return f.folder()->is_writable(); }));
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().is_open());
    const Names rw_items = ids(f.menu().items());
    CHECK(std::ranges::find(rw_items, "compress_zip") != rw_items.end());
    CHECK(std::ranges::find(rw_items, "compress_tar") != rw_items.end());
    CHECK(std::ranges::find(rw_items, "new_folder_with_selection") != rw_items.end());
    CHECK(std::ranges::find(rw_items, "create_link") != rw_items.end());
    f.menu().close();
}

TEST_CASE("context menu: Go to Link Target opens the target's folder, on it, for one link only") {
    Fixture f;
    fs::create_directories(f.dir.path / "elsewhere");
    std::ofstream{f.dir.path / "elsewhere" / "c.txt"} << "c";
    fs::create_symlink("../elsewhere/c.txt", f.photos / "to c");
    fs::create_symlink("gone.txt", f.photos / "nowhere");
    REQUIRE(run_until(f.loop, [&] { return f.folder()->entries().size() == 7; }));

    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    const Names shown = ids(f.menu().items());
    CHECK(std::ranges::find(shown, "go_to_link_target") == shown.end());
    CHECK(f.press(key(XKB_KEY_Escape)));
    f.select({"to c", "a.txt"});  // the cursor on a.txt
    CHECK_FALSE(f.browser.can_go_to_link_target());

    f.select({"nowhere"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("go_to_link_target");
    REQUIRE(run_until(f.loop, [&] { return !f.browser.status_bar().message().empty(); }));
    CHECK(f.browser.status_bar().message() == "“nowhere” leads to gone.txt, which is not there");
    CHECK(f.folder()->path() == f.photos);

    f.select({"to c"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    f.choose("go_to_link_target");
    REQUIRE(run_until(f.loop, [&] {
        const nordend::fs::Entry* cursor = f.folder()->cursor_entry();
        return f.folder()->path() == fs::canonical(f.dir.path) / "elsewhere" && cursor != nullptr &&
               cursor->name == "c.txt";
    }));
}

TEST_CASE(
    "context menu: Set Default Application in Open With opens the picker and respects scope") {
    Fixture f;
    std::string chosen_mime;
    std::string chosen_app;
    f.browser.set_default_app_handler([&](std::string mime_type, std::string app_id) {
        chosen_mime = std::move(mime_type);
        chosen_app = std::move(app_id);
    });

    // One file: "Set Default Application…" appears at the end of Open With after a separator.
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    const MenuItem& with = f.menu().items()[1];
    REQUIRE(with.id == "open_with");
    REQUIRE(with.children.size() == 3);
    CHECK(with.children[2].id == "set_default");
    CHECK(with.children[2].separator);
    CHECK(with.children[2].label == "Set Default Application…");

    // Choosing it opens the palette with the applications; Escape cancels without saving.
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Right)));
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.browser.command_palette().is_open());
    REQUIRE(f.browser.command_palette().items().size() == 2);
    CHECK(f.browser.command_palette().items()[0].label == "Viewer (default)");
    CHECK(f.browser.command_palette().items()[1].label == "Editor");
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.command_palette().is_open());
    CHECK(chosen_app.empty());

    // Selecting several files of the same type still offers it; Enter saves the chosen app.
    f.select({"a.txt", "b.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().items()[1].children.size() == 3);
    CHECK(f.menu().items()[1].children[2].id == "set_default");
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Right)));
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.browser.command_palette().is_open());
    CHECK(f.press(key(XKB_KEY_Down)));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(f.browser.command_palette().is_open());
    CHECK(chosen_mime == "text/plain");
    CHECK(chosen_app == "editor.desktop");

    // Mixed types, folders, empty app list and --pick hide "Set Default Application…".
    f.select({"a.txt", "P1.ORF"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(ids(f.menu().items()[1].children) == Names{"viewer.desktop", "editor.desktop"});
    f.menu().close();

    f.select({"sub"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(ids(f.menu().items()[1].children) == Names{"viewer.desktop", "editor.desktop"});
    f.menu().close();

    f.apps.clear();
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.menu().items()[1].children.size() == 1);
    CHECK(f.menu().items()[1].children[0].label == "No applications");
    f.menu().close();
    f.apps = {{.id = "viewer.desktop", .name = "Viewer", .is_default = true},
              {.id = "editor.desktop", .name = "Editor"}};

    // Inside an archive, on a file (not the "docs" folder): no Open With / Set Default.
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.dir.path / "basic.zip");
    f.browser.open(f.dir.path / "basic.zip");
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    REQUIRE(f.folder()->cursor_entry() != nullptr);
    REQUIRE_FALSE(f.folder()->cursor_entry()->is_directory());
    CHECK(f.press(key(XKB_KEY_Menu)));
    const Names archive_items = ids(f.menu().items());
    CHECK(std::ranges::find(archive_items, "open_with") == archive_items.end());
    f.menu().close();
    CHECK(std::ranges::none_of(f.browser.palette_items(), [](const auto& entry) {
        return entry.id == "command:set_default";
    }));

    // In the trash, on an actual trashed file: no Open With / Set Default.
    struct RestoreTrash {
        nordend::fs::TrashSources saved = nordend::fs::trash_sources();
        RestoreTrash() = default;
        RestoreTrash(const RestoreTrash&) = delete;
        RestoreTrash& operator=(const RestoreTrash&) = delete;
        RestoreTrash(RestoreTrash&&) = delete;
        RestoreTrash& operator=(RestoreTrash&&) = delete;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    } const restore_trash;

    nordend::fs::set_trash_sources({.home = f.dir.path / "Trash", .tops = {}, .uid = ::geteuid()});
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.settle());
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    REQUIRE(f.folder()->cursor_entry() != nullptr);
    REQUIRE_FALSE(f.folder()->cursor_entry()->is_directory());
    CHECK(f.press(key(XKB_KEY_Menu)));
    const Names trash_items = ids(f.menu().items());
    CHECK(std::ranges::find(trash_items, "open_with") == trash_items.end());
    f.menu().close();
    CHECK(std::ranges::none_of(f.browser.palette_items(), [](const auto& entry) {
        return entry.id == "command:set_default";
    }));

    // In --pick: hidden in Open With as well.
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    f.select({"b.txt"});
    CHECK(f.press(key(XKB_KEY_Menu)));
    CHECK(ids(f.menu().items()[1].children) == Names{"viewer.desktop", "editor.desktop"});
    f.menu().close();
}

TEST_CASE("context menu: New Folder with Selection is omitted in trash, results, archive, pick") {
    Fixture f;
    const auto menu_has = [&f](std::string_view id) {
        CHECK(f.press(key(XKB_KEY_Menu)));
        REQUIRE(f.menu().is_open());
        const Names shown = ids(f.menu().items());
        f.menu().close();
        return std::ranges::find(shown, id) != shown.end();
    };
    const auto palette_has = [&f](std::string_view id) {
        return std::ranges::any_of(f.browser.palette_items(),
                                   [id](const auto& entry) { return entry.id == id; });
    };

    // Normal writable folder: offered in both menu and palette.
    f.select({"a.txt"});
    CHECK(menu_has("new_folder_with_selection"));
    CHECK(palette_has("command:new_folder_with_selection"));

    // Inside an archive: omitted.
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.dir.path / "basic.zip");
    f.browser.open(f.dir.path / "basic.zip");
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    CHECK_FALSE(menu_has("new_folder_with_selection"));
    CHECK_FALSE(palette_has("command:new_folder_with_selection"));

    // In search results: omitted.
    f.browser.open(nordend::fs::search_path(f.photos, "a.txt"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    CHECK_FALSE(menu_has("new_folder_with_selection"));
    CHECK_FALSE(palette_has("command:new_folder_with_selection"));

    // In the trash: omitted.
    struct RestoreTrash {
        nordend::fs::TrashSources saved = nordend::fs::trash_sources();
        RestoreTrash() = default;
        RestoreTrash(const RestoreTrash&) = delete;
        RestoreTrash& operator=(const RestoreTrash&) = delete;
        RestoreTrash(RestoreTrash&&) = delete;
        RestoreTrash& operator=(RestoreTrash&&) = delete;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    } const restore_trash;

    nordend::fs::set_trash_sources({.home = f.dir.path / "Trash", .tops = {}, .uid = ::geteuid()});
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    f.select({"a.txt"});
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.settle());
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    CHECK_FALSE(menu_has("new_folder_with_selection"));
    CHECK_FALSE(palette_has("command:new_folder_with_selection"));

    // In --pick: omitted.
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    f.select({"b.txt"});
    CHECK_FALSE(menu_has("new_folder_with_selection"));
    CHECK_FALSE(palette_has("command:new_folder_with_selection"));
}

TEST_CASE("context menu: selection order, hidden entries, and search paths") {
    Fixture f;
    fs::create_directories(f.photos / ".hidden_dir");
    fs::create_directories(f.photos / "dir_a" / "deep");
    fs::create_directories(f.photos / "dir_b" / "deeper");
    std::ofstream{f.photos / ".hidden.txt"} << "h";
    std::ofstream{f.photos / "c.txt"} << "c";
    std::ofstream{f.photos / "dir_a" / "alpha.txt"} << "a";
    std::ofstream{f.photos / "dir_b" / "beta.txt"} << "b";
    const fs::path hidden_app = f.photos / ".hidden_tool.AppImage";
    const fs::path app_b = f.photos / "tool_b.AppImage";
    std::ofstream{hidden_app} << "x";
    std::ofstream{app_b} << "y";
    ::chmod(hidden_app.c_str(), 0644);
    ::chmod(app_b.c_str(), 0644);

    f.browser.set_show_hidden(true);
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.folder()->entries();
        return std::ranges::find(entries, "tool_b.AppImage", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, ".hidden_tool.AppImage", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, ".hidden.txt", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, ".hidden_dir", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b", &nordend::fs::Entry::name) != entries.end() &&
               std::ranges::find(entries, "c.txt", &nordend::fs::Entry::name) != entries.end();
    }));

    using Action = nordend::core::Config::Action;
    Action text;
    text.name = "Edit Text";
    text.exec = {"tool"};
    text.patterns = {"*.txt"};
    Names action_files;
    f.browser.set_actions({text}, [&](const Action& /*chosen*/, const std::vector<fs::path>& files,
                                      const fs::path& /*directory*/) {
        action_files.clear();
        for (const fs::path& file : files) {
            action_files.push_back(file.filename().string());
        }
    });
    Names script_files;
    f.browser.set_scripts({{.label = "run", .path = "/s/run"}},
                          [&](const nordend::fs::Script& /*script*/,
                              const std::vector<fs::path>& files, const fs::path& /*directory*/) {
                              script_files.clear();
                              for (const fs::path& file : files) {
                                  script_files.push_back(file.filename().string());
                              }
                          });

    // Non-contiguous selection picked out of order, including a hidden file: listing order kept.
    f.select({"c.txt", ".hidden.txt", "a.txt"});
    f.browser.open_menu(100, 100, false);
    const auto item_by_id = [&f](const std::string& id) -> const MenuItem& {
        const auto it = std::ranges::find(f.menu().items(), id, &MenuItem::id);
        REQUIRE(it != f.menu().items().end());
        return *it;
    };
    const std::function<void()> run_open_with = item_by_id("open_with").children.at(1).action;
    const std::function<void()> run_action = item_by_id("action:0").action;
    const std::function<void()> run_script = item_by_id("scripts").children.at(0).action;
    f.menu().close();

    run_open_with();
    CHECK(f.opened == Names{".hidden.txt", "a.txt", "c.txt"});
    run_action();
    CHECK(action_files == Names{".hidden.txt", "a.txt", "c.txt"});
    run_script();
    CHECK(script_files == Names{".hidden.txt", "a.txt", "c.txt"});

    // Non-contiguous folders including a hidden folder: Open in New Tabs keeps listing order.
    const std::size_t tabs_before = f.browser.tab_count();
    f.select({"dir_b", ".hidden_dir"});
    f.browser.open_menu(100, 100, false);
    f.choose("open_tab");
    REQUIRE(f.settle());
    REQUIRE(f.browser.tab_count() == tabs_before + 2);
    f.browser.select_tab(tabs_before);
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.photos / ".hidden_dir");
    f.browser.select_tab(tabs_before + 1);
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.photos / "dir_b");
    f.browser.select_tab(0);
    REQUIRE(f.settle());

    // Multiple non-contiguous runnable files including a hidden one.
    f.select({"tool_b.AppImage", ".hidden_tool.AppImage"});
    f.browser.open_menu(100, 100, false);
    CHECK(item_by_id("running").label == "Allow Running as Program");
    f.choose("running");
    const auto file_mode = [](const fs::path& file) {
        struct stat info{};
        REQUIRE(::stat(file.c_str(), &info) == 0);
        return info.st_mode & 07777U;
    };
    REQUIRE(run_until(f.loop,
                      [&] { return file_mode(hidden_app) == 0744U && file_mode(app_b) == 0744U; }));
    CHECK((file_mode(f.photos / "a.txt") & S_IXUSR) == 0);

    // Search results (names with folder paths): Open With and Open in New Tabs.
    f.browser.open(nordend::fs::search_path(f.photos, "txt"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.folder()->entries();
        return std::ranges::find(entries, "dir_a/alpha.txt", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b/beta.txt", &nordend::fs::Entry::name) !=
                   entries.end();
    }));
    f.select({"dir_b/beta.txt", "dir_a/alpha.txt"});
    f.browser.open_menu(100, 100, false);
    const std::function<void()> search_open_with = item_by_id("open_with").children.at(0).action;
    f.menu().close();
    search_open_with();
    CHECK(f.opened == Names{"dir_a/alpha.txt", "dir_b/beta.txt"});

    f.browser.open(nordend::fs::search_path(f.photos, "deep"));
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.folder()->entries();
        return std::ranges::find(entries, "dir_a/deep", &nordend::fs::Entry::name) !=
                   entries.end() &&
               std::ranges::find(entries, "dir_b/deeper", &nordend::fs::Entry::name) !=
                   entries.end();
    }));
    const std::size_t tabs_before_search = f.browser.tab_count();
    f.select({"dir_b/deeper", "dir_a/deep"});
    f.browser.open_menu(100, 100, false);
    f.choose("open_tab");
    REQUIRE(f.settle());
    REQUIRE(f.browser.tab_count() == tabs_before_search + 2);
    f.browser.select_tab(1);
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.photos / "dir_a" / "deep");
    f.browser.select_tab(2);
    REQUIRE(f.settle());
    CHECK(f.folder()->path() == f.photos / "dir_b" / "deeper");
}

TEST_CASE("context menu and palette: Copy and Move to Other Pane visibility rules") {
    Fixture f;
    const fs::path dest = f.dir.path / "dest";
    fs::create_directories(dest);
    fs::create_directories(f.photos / "sub" / "deep");

    const auto check_visibility = [&](bool expect_copy, bool expect_move) {
        CHECK(f.press(key(XKB_KEY_Menu)));
        REQUIRE(f.menu().is_open());
        const auto copy_it = std::ranges::find(f.menu().items(), "copy_other_pane", &MenuItem::id);
        const auto move_it = std::ranges::find(f.menu().items(), "move_other_pane", &MenuItem::id);
        CHECK((copy_it != f.menu().items().end()) == expect_copy);
        CHECK((move_it != f.menu().items().end()) == expect_move);
        if (copy_it != f.menu().items().end()) {
            CHECK(copy_it->label == "Copy to Other Pane");
            CHECK(copy_it->keys.empty());
        }
        if (move_it != f.menu().items().end()) {
            CHECK(move_it->label == "Move to Other Pane");
            CHECK(move_it->keys.empty());
        }
        f.menu().close();

        const auto palette = f.browser.palette_items();
        const auto pal_copy =
            std::ranges::find(palette, "command:copy_other_pane", &nordend::views::PaletteItem::id);
        const auto pal_move =
            std::ranges::find(palette, "command:move_other_pane", &nordend::views::PaletteItem::id);
        CHECK((pal_copy != palette.end()) == expect_copy);
        CHECK((pal_move != palette.end()) == expect_move);
        if (pal_copy != palette.end()) {
            CHECK(pal_copy->label == "Copy to Other Pane");
            CHECK(pal_copy->keys.empty());
            const auto same_it = std::ranges::find(palette, "command:same_other_pane",
                                                   &nordend::views::PaletteItem::id);
            REQUIRE(same_it != palette.end());
            CHECK(pal_copy == std::next(same_it));
        }
        if (pal_move != palette.end()) {
            CHECK(pal_move->label == "Move to Other Pane");
            CHECK(pal_move->keys.empty());
        }
    };

    // Without split view: hidden.
    f.select({"a.txt"});
    check_visibility(false, false);

    // Split view on the same folder: hidden.
    f.browser.toggle_split();
    REQUIRE(f.settle());
    f.browser.switch_pane();
    f.select({"a.txt"});
    check_visibility(false, false);

    // Different folder in the other pane: shown with a selection, hidden without one.
    f.browser.open_in_other_pane(dest);
    REQUIRE(f.settle());
    check_visibility(true, true);
    f.select({});
    check_visibility(false, false);
    f.select({"a.txt"});

    // Other pane showing trash: hidden.
    struct RestoreTrash {
        nordend::fs::TrashSources saved = nordend::fs::trash_sources();
        RestoreTrash() = default;
        RestoreTrash(const RestoreTrash&) = delete;
        RestoreTrash& operator=(const RestoreTrash&) = delete;
        RestoreTrash(RestoreTrash&&) = delete;
        RestoreTrash& operator=(RestoreTrash&&) = delete;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    } const restore_trash;

    nordend::fs::set_trash_sources({.home = f.dir.path / "Trash", .tops = {}, .uid = ::geteuid()});
    f.browser.open_in_other_pane(nordend::fs::trash_path());
    REQUIRE(f.settle());
    check_visibility(false, false);

    // Other pane showing search results: hidden.
    f.browser.open_in_other_pane(nordend::fs::search_path(f.photos, "txt"));
    REQUIRE(f.settle());
    check_visibility(false, false);

    // Other pane showing an archive: hidden.
    const fs::path archive = f.dir.path / "basic.zip";
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", archive);
    f.browser.open_in_other_pane(archive);
    REQUIRE(f.settle());
    check_visibility(false, false);

    // Destination folder is in the selection or under it: hidden.
    f.select({"sub"});
    f.browser.open_in_other_pane(f.photos / "sub");
    REQUIRE(f.settle());
    check_visibility(false, false);
    f.browser.open_in_other_pane(f.photos / "sub" / "deep");
    REQUIRE(f.settle());
    check_visibility(false, false);
    f.select({"a.txt", "sub"});
    check_visibility(false, false);
    f.select({"a.txt"});
    check_visibility(true, true);

    // Phone in the other pane hides both; phone in the active pane shows only Copy.
    const fs::path phone = f.dir.path / "phone";
    fs::create_directories(phone);
    std::ofstream{phone / "IMG_0001.JPG"} << "jpg";
    struct stat phone_info{};
    REQUIRE(::stat(phone.c_str(), &phone_info) == 0);
    const fs::path mountinfo = f.dir.path / "mountinfo";
    std::ofstream{mountinfo} << std::format("1 0 {}:{} / {} rw - fuse.jmtpfs source rw\n",
                                            major(phone_info.st_dev), minor(phone_info.st_dev),
                                            fs::canonical(phone).string());
    f.browser.set_mountinfo(mountinfo);
    f.browser.open_in_other_pane(phone);
    REQUIRE(f.settle());
    check_visibility(false, false);

    f.browser.switch_pane();
    f.browser.open_in_other_pane(dest);
    REQUIRE(f.settle());
    f.select({"IMG_0001.JPG"});
    check_visibility(true, false);

    // Source in an archive: only Copy is shown.
    f.browser.open(archive);
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"a.txt"});
    check_visibility(true, false);

    // Source in the trash: neither is shown.
    f.browser.open(f.photos);
    REQUIRE(f.settle());
    f.select({"b.txt"});
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.settle());
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&f] { return f.folder() && !f.folder()->entries().empty(); }));
    f.select({"b.txt"});
    check_visibility(false, false);
}
