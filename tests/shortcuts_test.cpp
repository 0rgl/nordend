#include "nordend/views/shortcuts.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/shortcuts_overlay.hpp"
#include "nordend/views/status_bar.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Command;
using nordend::views::Folder;
using nordend::views::Shortcut;
using nordend::views::shortcuts;
namespace scope = nordend::views::scope;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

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

bool cursor_name_is(const Folder& folder, std::string_view name) {
    const nordend::fs::Entry* entry = folder.cursor_entry();
    return entry != nullptr && entry->name == name;
}

KeyEvent chord(xkb_keysym_t keysym, Modifiers modifiers) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    if (keysym >= XKB_KEY_space && keysym <= XKB_KEY_asciitilde) {
        event.text = std::string(1, static_cast<char>(keysym));  // as a keyboard sends it
    }
    return event;
}

std::string describe(const KeyEvent& event) {
    std::string out;
    out += event.modifiers.ctrl ? "Ctrl+" : "";
    out += event.modifiers.shift ? "Shift+" : "";
    out += event.modifiers.alt ? "Alt+" : "";
    std::array<char, 64> name{};
    xkb_keysym_get_name(event.keysym, name.data(), name.size());
    return out + name.data();
}

// root/{sub/{inner.txt}, a.txt, b.txt}
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    Fixture() {
        make_files();
        browser.set_home_trash(dir.path / "Trash");  // Delete trashes them here, never in the home
        browser.set_places({{.label = "root", .path = root, .icon = "folder"},
                            {.label = "sub", .path = root / "sub", .icon = "folder"}});
    }

    // The files again, after Delete took some.
    void make_files() const {
        fs::create_directories(root / "sub");
        for (const char* name : {"sub/inner.txt", "a.txt", "b.txt"}) {
            if (!fs::exists(root / name)) {
                std::ofstream{root / name} << name;
            }
        }
    }

    std::shared_ptr<Folder> folder() {
        switch (browser.mode()) {
            case Browser::Mode::grid:
                return browser.grid().folder();
            case Browser::Mode::details:
                return browser.details().folder();
            case Browser::Mode::columns:
                break;
        }
        return browser.columns().focused_folder();
    }

    // The root in mode, loaded, the cursor on cursor_on, nothing over the view.
    void reset(Browser::Mode mode, const std::string& cursor_on = "sub") {
        // A new folder, say; an undone Delete may ask about a name made again meanwhile.
        REQUIRE(run_until(loop, [&] {
            if (browser.conflict_dialog().is_open()) {
                browser.cancel_transfer();
            }
            return !browser.loading();
        }));
        browser.name_editor().cancel();
        REQUIRE_FALSE(browser.name_editor().active());
        if (browser.rename_panel().is_open()) {
            browser.key(chord(XKB_KEY_Escape, {}), Browser::Clock::now());
        }
        REQUIRE_FALSE(browser.rename_panel().is_open());
        browser.path_entry().close();
        browser.quick_look().close();
        browser.shortcuts_overlay().close();
        browser.context_menu().close();
        browser.command_palette().close();
        browser.confirm_dialog().close();
        browser.quit_dialog().close();
        browser.close_split();
        browser.sidebar().set_focused(false);
        make_files();
        browser.open(root);
        browser.set_mode(mode);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        folder()->select_name(cursor_on);
        REQUIRE(run_until(loop, [&] { return folder()->cursor_entry() != nullptr; }));
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }
};

constexpr std::array<Browser::Mode, 3> kModes{Browser::Mode::columns, Browser::Mode::grid,
                                              Browser::Mode::details};

std::uint16_t scope_of(Browser::Mode mode) {
    switch (mode) {
        case Browser::Mode::grid:
            return scope::kGrid;
        case Browser::Mode::details:
            return scope::kDetails;
        case Browser::Mode::columns:
            break;
    }
    return scope::kColumns;
}

// Every chord a shortcut stands for.
std::vector<KeyEvent> chords_of(const Shortcut& shortcut) {
    std::vector<KeyEvent> out;
    for (const xkb_keysym_t keysym : shortcut.keysyms) {
        if (keysym != XKB_KEY_NoSymbol) {
            out.push_back(chord(keysym, shortcut.modifiers));
        }
    }
    return out;
}

}  // namespace

TEST_CASE("shortcuts: headings in capitals in any language") {
    CHECK(nordend::views::upper_case("Navigation") == "NAVIGATION");
    CHECK(nordend::views::upper_case("Skróty i zaznaczanie") == "SKRÓTY I ZAZNACZANIE");
    CHECK(nordend::views::upper_case("Сортировка") == "СОРТИРОВКА");
    // ß has no capital of its own in towupper: it stays.
    CHECK(nordend::views::upper_case("Ansicht · Größe") == "ANSICHT · GRÖßE");
}

TEST_CASE("shortcuts: the groups are the overlay's") {
    const std::vector<std::string_view> groups = nordend::views::overlay_groups();
    const std::set<std::string_view> expected{groups.begin(), groups.end()};
    for (const Shortcut& shortcut : shortcuts()) {
        CHECK_MESSAGE(expected.contains(shortcut.group), shortcut.group);
        CHECK(shortcut.scope != 0);
        CHECK(!chords_of(shortcut).empty());
    }
}

TEST_CASE("shortcuts: every one listed for a view works there") {
    Fixture f;
    for (const Browser::Mode mode : kModes) {
        for (const Shortcut& shortcut : shortcuts()) {
            if ((shortcut.scope & scope_of(mode)) == 0) {
                continue;
            }
            for (const KeyEvent& event : chords_of(shortcut)) {
                f.reset(mode);
                if (shortcut.command == Command::switch_pane) {
                    // Tab only consumes the key while split view is open.
                    CHECK_FALSE(f.browser.key(event, Browser::Clock::now()));
                    f.browser.toggle_split();
                    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
                }
                CHECK_MESSAGE(f.browser.key(event, Browser::Clock::now()),
                              describe(event) << " in mode " << static_cast<int>(mode));
            }
        }
    }
}

TEST_CASE("shortcuts: every one listed for the sidebar and Quick Look works there") {
    Fixture f;
    for (const Shortcut& shortcut : shortcuts()) {
        for (const KeyEvent& event : chords_of(shortcut)) {
            if ((shortcut.scope & scope::kSidebar) != 0) {
                f.reset(Browser::Mode::grid);
                f.browser.sidebar().set_focused(true);
                CHECK_MESSAGE(f.browser.key(event, Browser::Clock::now()),
                              describe(event) << " in the sidebar");
            }
            if ((shortcut.scope & scope::kQuickLook) != 0) {
                f.reset(Browser::Mode::grid, "a.txt");
                if (shortcut.command == Command::switch_pane) {
                    // Tab without split view does not swallow the key in Quick Look either.
                    f.browser.key(chord(XKB_KEY_space, {}), Browser::Clock::now());
                    REQUIRE(f.browser.quick_look().is_open());
                    CHECK_FALSE(f.browser.key(event, Browser::Clock::now()));
                    CHECK(f.browser.quick_look().is_open());
                    f.browser.toggle_split();
                    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
                    f.folder()->select_name("a.txt");
                    REQUIRE(
                        run_until(f.loop, [&] { return f.folder()->cursor_entry() != nullptr; }));
                }
                f.browser.key(chord(XKB_KEY_space, {}), Browser::Clock::now());
                REQUIRE(f.browser.quick_look().is_open());
                CHECK_MESSAGE(f.browser.key(event, Browser::Clock::now()), describe(event)
                                                                               << " in Quick Look");
            }
        }
    }
}

TEST_CASE("shortcuts: Ctrl+L is listed once and opens the path field") {
    int found = 0;
    for (const Shortcut& shortcut : shortcuts()) {
        if (shortcut.command != Command::path_entry) {
            continue;
        }
        ++found;
        CHECK(shortcut.keys == "Ctrl+L");
        CHECK(shortcut.action == "Type a path (Tab completes)");
        CHECK(shortcut.scope == (scope::kViews | scope::kSidebar | scope::kQuickLook));
        CHECK(shortcut.keysyms ==
              std::array<xkb_keysym_t, 8>{XKB_KEY_l, XKB_KEY_L, 0, 0, 0, 0, 0, 0});
    }
    CHECK(found == 1);
    // It works in every view, and from the sidebar's keyboard, where it takes the keyboard
    // back with it.
    Fixture f;
    for (const Browser::Mode mode : kModes) {
        f.reset(mode);
        CHECK(f.browser.key(chord(XKB_KEY_l, Modifiers{.ctrl = true}), Browser::Clock::now()));
        CHECK(f.browser.path_entry().active());
    }
    f.reset(Browser::Mode::grid);
    f.browser.sidebar().set_focused(true);
    CHECK(f.browser.key(chord(XKB_KEY_L, Modifiers{.ctrl = true}), Browser::Clock::now()));
    CHECK(f.browser.path_entry().active());
    CHECK_FALSE(f.browser.sidebar().focused());
}

TEST_CASE("shortcuts: every one listed for renaming works in the name's field") {
    Fixture f;
    for (const Shortcut& shortcut : shortcuts()) {
        if ((shortcut.scope & scope::kEditor) == 0) {
            continue;
        }
        for (const KeyEvent& event : chords_of(shortcut)) {
            f.reset(Browser::Mode::details, "a.txt");
            f.browser.key(chord(XKB_KEY_F2, {}), Browser::Clock::now());
            REQUIRE(f.browser.name_editor().active());
            CHECK_MESSAGE(f.browser.key(event, Browser::Clock::now()), describe(event));
        }
    }
}

TEST_CASE("shortcuts: nothing else does anything") {
    // The keys a file manager could plausibly react to, with each modifier.
    std::vector<xkb_keysym_t> keys{
        XKB_KEY_Up,        XKB_KEY_Down,   XKB_KEY_Left,       XKB_KEY_Right,  XKB_KEY_Page_Up,
        XKB_KEY_Page_Down, XKB_KEY_Home,   XKB_KEY_End,        XKB_KEY_Return, XKB_KEY_KP_Enter,
        XKB_KEY_BackSpace, XKB_KEY_Escape, XKB_KEY_space,      XKB_KEY_Tab,    XKB_KEY_Delete,
        XKB_KEY_Insert,    XKB_KEY_plus,   XKB_KEY_minus,      XKB_KEY_equal,  XKB_KEY_question,
        XKB_KEY_slash,     XKB_KEY_KP_Add, XKB_KEY_KP_Subtract};
    for (xkb_keysym_t key = XKB_KEY_a; key <= XKB_KEY_z; ++key) {
        keys.push_back(key);
    }
    for (xkb_keysym_t key = XKB_KEY_0; key <= XKB_KEY_9; ++key) {
        keys.push_back(key);
    }
    for (xkb_keysym_t key = XKB_KEY_F1; key <= XKB_KEY_F12; ++key) {
        keys.push_back(key);
    }
    const std::array<Modifiers, 6> modifiers{Modifiers{},
                                             Modifiers{.ctrl = true},
                                             Modifiers{.shift = true},
                                             Modifiers{.alt = true},
                                             Modifiers{.ctrl = true, .shift = true},
                                             Modifiers{.ctrl = true, .alt = true}};
    Fixture f;
    for (const Browser::Mode mode : kModes) {
        f.reset(mode);
        for (const xkb_keysym_t key : keys) {
            for (const Modifiers& mods : modifiers) {
                const KeyEvent event = chord(key, mods);
                if (!f.browser.key(event, Browser::Clock::now())) {
                    continue;
                }
                CHECK_MESSAGE((nordend::views::listed(event, scope_of(mode)) ||
                               nordend::views::command_for(event) != Command::none ||
                               nordend::views::typed_character(event)),
                              describe(event) << " in mode " << static_cast<int>(mode));
                f.reset(mode);
            }
        }
    }
    // Ctrl+Q is the window's: the browser leaves it alone.
    f.reset(Browser::Mode::grid);
    CHECK_FALSE(f.browser.key(chord(XKB_KEY_q, {.ctrl = true}), Browser::Clock::now()));
}

TEST_CASE("shortcuts: the overlay opens and closes, and takes every key meanwhile") {
    Fixture f;
    f.reset(Browser::Mode::details);
    const auto now = Browser::Clock::now();
    f.browser.key(chord(XKB_KEY_F1, {}), now);
    CHECK(f.browser.shortcuts_overlay().is_open());
    CHECK(f.browser.key(chord(XKB_KEY_Down, {}), now));
    CHECK(cursor_name_is(*f.folder(), "sub"));
    f.browser.key(chord(XKB_KEY_Escape, {}), now);
    CHECK_FALSE(f.browser.shortcuts_overlay().is_open());
    // "?" comes with Shift on most layouts.
    f.browser.key(chord(XKB_KEY_question, {.shift = true}), now);
    CHECK(f.browser.shortcuts_overlay().is_open());
    f.browser.key(chord(XKB_KEY_question, {.shift = true}), now);
    CHECK_FALSE(f.browser.shortcuts_overlay().is_open());
}

TEST_CASE("shortcuts: Ctrl+Alt+N makes a new empty file, Ctrl+N stays free") {
    const auto list = shortcuts();
    std::size_t folder_at = list.size();
    std::size_t file_at = list.size();
    int found = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].command == Command::new_folder) {
            folder_at = i;
        }
        if (list[i].command == Command::new_file) {
            ++found;
            file_at = i;
            CHECK(list[i].group == "Files");
            CHECK(list[i].keys == "Ctrl+Alt+N");
            CHECK(list[i].action == "New empty file");
            CHECK(list[i].scope == (scope::kViews | scope::kQuickLook));
            CHECK(list[i].modifiers == Modifiers{.ctrl = true, .alt = true});
            CHECK(list[i].keysyms ==
                  std::array<xkb_keysym_t, 8>{XKB_KEY_n, XKB_KEY_N, 0, 0, 0, 0, 0, 0});
        }
    }
    CHECK(found == 1);
    CHECK(file_at == folder_at + 1);
    CHECK(nordend::views::command_for(chord(XKB_KEY_n, Modifiers{.ctrl = true})) == Command::none);

    Fixture f;
    f.reset(Browser::Mode::columns, "a.txt");
    CHECK_FALSE(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true}), Browser::Clock::now()));

    // Works from Quick Look too: closes Quick Look, makes an empty file, opens the name editor,
    // and Ctrl+Z undoes it.
    f.browser.key(chord(XKB_KEY_space, {}), Browser::Clock::now());
    REQUIRE(f.browser.quick_look().is_open());
    CHECK(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true, .alt = true}),
                        Browser::Clock::now()));
    CHECK_FALSE(f.browser.quick_look().is_open());
    REQUIRE(run_until(f.loop,
                      [&] { return !f.browser.loading() && f.browser.name_editor().active(); }));
    CHECK(fs::is_regular_file(f.root / "New File"));
    CHECK(fs::file_size(f.root / "New File") == 0);
    CHECK(f.browser.name_editor().field().text() == "New File");

    f.browser.key(chord(XKB_KEY_Escape, {}), Browser::Clock::now());
    REQUIRE_FALSE(f.browser.name_editor().active());
    CHECK(f.browser.key(chord(XKB_KEY_z, Modifiers{.ctrl = true}), Browser::Clock::now()));
    REQUIRE(run_until(f.loop,
                      [&] { return !f.browser.loading() && !fs::exists(f.root / "New File"); }));

    // In the trash: refused with the same message as other write commands.
    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        explicit RestoreTrash(nordend::fs::TrashSources s) : saved{std::move(s)} {}

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }

        RestoreTrash(const RestoreTrash&) = delete;
        RestoreTrash& operator=(const RestoreTrash&) = delete;
        RestoreTrash(RestoreTrash&&) = delete;
        RestoreTrash& operator=(RestoreTrash&&) = delete;
    } restore_trash{nordend::fs::trash_sources()};

    nordend::fs::set_trash_sources({.home = f.dir.path / "Trash", .tops = {}, .uid = ::geteuid()});
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true, .alt = true}),
                        Browser::Clock::now()));
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(f.browser.status_bar().message() == "The trash only gives back: right click, Restore");

    // Inside an archive: read-only message.
    const fs::path archive_path = f.dir.path / "basic.zip";
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", archive_path);
    nordend::fs::forget_archive_trees();
    f.browser.open(archive_path);
    REQUIRE(run_until(
        f.loop, [&] { return !f.browser.loading() && f.folder() && f.folder()->is_archive(); }));
    CHECK(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true, .alt = true}),
                        Browser::Clock::now()));
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(f.browser.status_bar().message() == "Nothing inside an archive can be changed");

    // Read-only folder: reports the error in the status bar without creating a file.
    if (::geteuid() == 0) {
        MESSAGE("skipping read-only folder check as root");
    } else {
        const fs::path ro = f.dir.path / "readonly";
        fs::create_directory(ro);

        struct RestorePerms {
            fs::path path;

            explicit RestorePerms(fs::path p) : path{std::move(p)} {}

            ~RestorePerms() {
                std::error_code ignored;
                fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace, ignored);
            }

            RestorePerms(const RestorePerms&) = delete;
            RestorePerms& operator=(const RestorePerms&) = delete;
            RestorePerms(RestorePerms&&) = delete;
            RestorePerms& operator=(RestorePerms&&) = delete;
        } restore_perms{ro};

        fs::permissions(ro, fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace);
        f.browser.open(ro);
        REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
        CHECK(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true, .alt = true}),
                            Browser::Clock::now()));
        REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
        CHECK_FALSE(fs::exists(ro / "New File"));
        CHECK_FALSE(f.browser.name_editor().active());
        CHECK(f.browser.status_bar().message().starts_with("Cannot make a file in readonly: "));
    }

    // In --pick: makes the file and opens the name editor, just like New Empty File from Ctrl+K.
    f.reset(Browser::Mode::columns, "a.txt");
    f.browser.set_pick(Browser::Pick{}, [](const Browser::Picked&) {}, [] {});
    CHECK(f.browser.key(chord(XKB_KEY_n, Modifiers{.ctrl = true, .alt = true}),
                        Browser::Clock::now()));
    REQUIRE(run_until(f.loop,
                      [&] { return !f.browser.loading() && f.browser.name_editor().active(); }));
    CHECK(fs::is_regular_file(f.root / "New File"));
    CHECK(f.browser.name_editor().field().text() == "New File");
    f.browser.name_editor().cancel();
}

TEST_CASE("status bar: the status and the free space") {
    Fixture f;
    f.reset(Browser::Mode::details);
    std::shared_ptr<Folder> folder = f.folder();
    CHECK(nordend::views::status_of(*folder) == "3 items");
    folder->select_all();
    CHECK(nordend::views::status_of(*folder) == "3 of 3 selected");

    nordend::views::StatusBar& bar = f.browser.status_bar();
    bar.update(*folder);
    REQUIRE(run_until(f.loop, [&] { return !bar.loading(); }));
    REQUIRE(bar.free_space().has_value());
    CHECK(bar.free_space().value_or(nordend::views::FreeSpace{}).total > 0);
    bar.update(*folder);
    CHECK_FALSE(bar.loading());  // known for this listing

    // A file arrives: the listing changes, and the free space is read again.
    std::ofstream{f.root / "c.txt"} << "c";
    REQUIRE(run_until(f.loop, [&] { return folder->entries().size() == 4; }));
    bar.update(*folder);
    CHECK(bar.loading());
    CHECK(run_until(f.loop, [&] { return !bar.loading(); }));
}
