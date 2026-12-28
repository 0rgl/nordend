#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/text_field.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::ui::TextField;
using nordend::views::Browser;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace ops = nordend::fs;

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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}, std::string text = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.text = std::move(text);
    return event;
}

KeyEvent typed(std::string text) { return key(XKB_KEY_NoSymbol, {}, std::move(text)); }

std::string selected(const TextField& field) {
    const auto [first, last] = field.selection();
    return field.text().substr(first, last - first);
}

// The left button's events.
PointerEvent pointer(PointerEvent::Kind kind, float x, float y, int clicks = 1,
                     bool shift = false) {
    return {.kind = kind,
            .x = x,
            .y = y,
            .button = PointerButton::left,
            .click_count = clicks,
            .modifiers = {.shift = shift}};
}

// The GL context the drawing needs; nullptr where the platform has none (the tests then stop).
std::unique_ptr<nordend::ui::Offscreen> offscreen(std::int32_t width, std::int32_t height) {
    try {
        return std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

std::vector<std::string> listing(const fs::path& directory) {
    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

}  // namespace

TEST_CASE("operations: names that cannot be") {
    CHECK(ops::name_problem("photo.ORF") == std::nullopt);
    CHECK(ops::name_problem(" spaced ") == std::nullopt);
    CHECK(ops::name_problem("").has_value());
    CHECK(ops::name_problem(".").has_value());
    CHECK(ops::name_problem("..").has_value());
    CHECK(ops::name_problem("a/b") == std::optional<std::string>{"A name cannot contain /"});
    CHECK(ops::name_problem(std::string(256, 'x')).has_value());
    CHECK(ops::name_problem(std::string(255, 'x')) == std::nullopt);
}

TEST_CASE("operations: an extension starts at the last dot, or at .tar before a compressor's") {
    CHECK(ops::extension_start("photo.ORF") == 5);
    CHECK(ops::extension_start("backup.tar.gz") == 6);
    CHECK(ops::extension_start("backup.TAR.ZST") == 6);
    CHECK(ops::extension_start("x.tar.Z") == 1);
    CHECK(ops::extension_start("x.tar.lrz") == 1);
    CHECK(ops::extension_start("notes.tar") == 5);
    CHECK(ops::extension_start("song.mp3.gz") == 8);  // after .tar only
    CHECK(ops::extension_start("guitar.gz") == 6);
    CHECK(ops::extension_start("a.tar.gzip") == 5);
    CHECK(ops::extension_start(".tar.gz") == 4);  // a hidden file's name
    CHECK(ops::extension_start(".bashrc") == 7);
    CHECK(ops::extension_start("notes") == 5);
}

TEST_CASE("operations: names that may be another file's short name on FAT") {
    for (const char* name : {"PROGRA~1.TXT", "PROGRA~1", "progra~1.txt", "A~1.B", "~1.TXT",
                             "FOOBA~XY.TXT", "ŻÓŁĆŻÓ~1.TXT", "PROGRA~1.TXT."}) {
        CAPTURE(name);
        CHECK(ops::may_be_short_name(name));
    }
    for (const char* name : {"", ".", "~", "notes.txt~", "notes.~1~", "PROGRAM~1.TXT", "A~1.TEXT",
                             "A~1.B.C", "A~ 1.TXT", "notes.txt", "a.b~1"}) {
        CAPTURE(name);
        CHECK_FALSE(ops::may_be_short_name(name));
    }
}

TEST_CASE("operations: a default name from a catalog never leads out of the folder") {
    CHECK(ops::default_name("Nowy katalog", "New Folder") == "Nowy katalog");
    CHECK(ops::default_name("Nowy/katalog", "New Folder") == "New Folder");
    CHECK(ops::default_name("..", "New Folder") == "New Folder");
    CHECK(ops::default_name("", "New Folder") == "New Folder");
}

TEST_CASE("operations: a new folder takes the first free name") {
    TempDir dir;
    CHECK(ops::make_folder(dir.path, "New Folder").name == "New Folder");
    CHECK(ops::make_folder(dir.path, "New Folder").name == "New Folder 2");
    static_cast<void>(dir.write("New Folder 3", "a file takes the name too"));
    CHECK(ops::make_folder(dir.path, "New Folder").name == "New Folder 4");
    CHECK(fs::is_directory(dir.path / "New Folder 4"));
    const ops::MadeFolder missing = ops::make_folder(dir.path / "missing", "New Folder");
    CHECK(missing.name.empty());
    CHECK(missing.error == std::errc::no_such_file_or_directory);
}

TEST_CASE("operations: darktable sidecars follow their photo") {
    using Renames = std::vector<std::pair<std::string, std::string>>;
    const std::vector<std::string> names{"P1.ORF",          "P1.ORF.xmp",    "P1_01.ORF.xmp",
                                         "P1_12.ORF.xmp",   "P1_1.ORF.xmp",  "P1_ab.ORF.xmp",
                                         "P1.JPG.xmp",      "P10.ORF.xmp",   "P1_2024.ORF",
                                         "P1_2024.ORF.xmp", "P1.ORF.xmp.bak"};
    CHECK(ops::sidecar_renames(names, "P1.ORF", "Lake.ORF") ==
          Renames{{"P1.ORF.xmp", "Lake.ORF.xmp"},
                  {"P1_01.ORF.xmp", "Lake_01.ORF.xmp"},
                  {"P1_12.ORF.xmp", "Lake_12.ORF.xmp"}});
    // A new extension goes into the duplicates' names too.
    CHECK(ops::sidecar_renames(names, "P1.ORF", "Lake.orf") ==
          Renames{{"P1.ORF.xmp", "Lake.orf.xmp"},
                  {"P1_01.ORF.xmp", "Lake_01.orf.xmp"},
                  {"P1_12.ORF.xmp", "Lake_12.orf.xmp"}});
    CHECK(ops::sidecar_renames(names, "P1.ORF", "P1.ORF").empty());
    CHECK(ops::sidecar_renames(names, "P1.ORF.xmp", "x.xmp").empty());  // a sidecar alone
}

TEST_CASE("operations: the sidecar index finds what sidecars_of() finds") {
    const std::array<std::string_view, 13> pieces{
        "P", "P1", "_", "_01", "_12", "_1", ".ORF", ".orf", ".jpg", ".xmp", ".tar", ".gz", "."};
    std::mt19937 random{7};  // NOLINT(bugprone-random-generator-seed): the same folders each run
    for (int round = 0; round < 3000; ++round) {
        std::vector<std::string> names;
        const auto count = std::uniform_int_distribution<std::size_t>{1, 12}(random);
        for (std::size_t i = 0; i < count; ++i) {
            std::string name;
            const auto parts = std::uniform_int_distribution<std::size_t>{1, 5}(random);
            for (std::size_t j = 0; j < parts; ++j) {
                name += pieces.at(std::uniform_int_distribution<std::size_t>{0, 12}(random));
            }
            if (std::ranges::find(names, name) == names.end()) {
                names.push_back(std::move(name));
            }
        }
        const ops::SidecarIndex index{names};
        std::vector<std::string> asked = names;
        for (const std::string& name : names) {
            if (name.ends_with(".xmp")) {
                asked.push_back(name.substr(0, name.size() - 4));  // its photo, there or not
            }
        }
        for (const std::string& name : asked) {
            CAPTURE(name);
            CHECK(index.of(name) == ops::sidecars_of(names, name));
        }
    }
}

TEST_CASE("operations: rename never replaces, and takes the sidecars along") {
    TempDir dir;
    static_cast<void>(dir.write("P1.ORF", "raw"));
    static_cast<void>(dir.write("P1.ORF.xmp", "edits"));
    static_cast<void>(dir.write("P1_01.ORF.xmp", "duplicate"));
    static_cast<void>(dir.write("other.txt", "other"));

    ops::Renamed renamed = ops::rename_entry(dir.path, "P1.ORF", "Lake.ORF");
    CHECK_FALSE(renamed.error);
    CHECK(renamed.sidecars == 2);
    CHECK(listing(dir.path) ==
          std::vector<std::string>{"Lake.ORF", "Lake.ORF.xmp", "Lake_01.ORF.xmp", "other.txt"});

    // A taken name: nothing moves.
    renamed = ops::rename_entry(dir.path, "Lake.ORF", "other.txt");
    CHECK(renamed.error == std::errc::file_exists);
    CHECK(renamed.problem == "other.txt already exists");
    // A taken sidecar name: nothing moves either, the photo included.
    static_cast<void>(dir.write("Sea.ORF.xmp", "someone else's"));
    renamed = ops::rename_entry(dir.path, "Lake.ORF", "Sea.ORF");
    CHECK(renamed.error == std::errc::file_exists);
    CHECK(renamed.problem == "Sea.ORF.xmp already exists");
    CHECK(fs::exists(dir.path / "Lake.ORF"));
    std::ifstream other{dir.path / "other.txt"};
    std::string text;
    std::getline(other, text);
    CHECK(text == "other");

    // A folder is renamed alone.
    fs::create_directory(dir.path / "trip");
    static_cast<void>(dir.write("trip.xmp", "not a sidecar of a folder"));
    CHECK_FALSE(ops::rename_entry(dir.path, "trip", "journey").error);
    CHECK(fs::exists(dir.path / "trip.xmp"));

    renamed = ops::rename_entry(dir.path, "missing", "x");
    CHECK(renamed.error == std::errc::no_such_file_or_directory);
}

TEST_CASE("operations: a change of case only, also where case does not count") {
    TempDir dir;
    static_cast<void>(dir.write("P1.JPG", "photo"));
    static_cast<void>(dir.write("P1.JPG.xmp", "edits"));

    const ops::Renamed renamed = ops::rename_entry(dir.path, "P1.JPG", "P1.jpg");
    CHECK_FALSE(renamed.error);
    CHECK(renamed.sidecars == 1);
    CHECK(listing(dir.path) == std::vector<std::string>{"P1.jpg", "P1.jpg.xmp"});

    // Beyond ASCII too.
    static_cast<void>(dir.write("Ärger.txt", "text"));
    CHECK_FALSE(ops::rename_entry(dir.path, "Ärger.txt", "ärger.txt").error);
    CHECK(fs::exists(dir.path / "ärger.txt"));
    fs::remove(dir.path / "ärger.txt");

    // A file with another link elsewhere changes case all the same.
    fs::create_hard_link(dir.path / "P1.jpg", dir.path / "backup.jpg");
    CHECK_FALSE(ops::rename_entry(dir.path, "P1.jpg", "P1.JPG").error);
    CHECK(listing(dir.path) == std::vector<std::string>{"P1.JPG", "P1.JPG.xmp", "backup.jpg"});
    fs::remove(dir.path / "backup.jpg");
    REQUIRE_FALSE(ops::rename_entry(dir.path, "P1.JPG", "P1.jpg").error);

    // Where case counts, two names can be one file (a hard link): neither is taken away.
    std::error_code linked;
    fs::create_hard_link(dir.path / "P1.jpg", dir.path / "P1.JPG", linked);
    if (!linked) {
        CHECK(ops::rename_entry(dir.path, "P1.jpg", "P1.JPG").error == std::errc::file_exists);
        CHECK(listing(dir.path) == std::vector<std::string>{"P1.JPG", "P1.jpg", "P1.jpg.xmp"});
    }
}

TEST_CASE("operations: a folder without write permission says so") {
    if (geteuid() == 0) {
        return;  // root writes anywhere
    }
    TempDir dir;
    static_cast<void>(dir.write("a.txt", "a"));
    fs::permissions(dir.path, fs::perms::owner_read | fs::perms::owner_exec);
    const ops::Renamed renamed = ops::rename_entry(dir.path, "a.txt", "b.txt");
    const ops::MadeFolder made = ops::make_folder(dir.path, "New Folder");
    fs::permissions(dir.path, fs::perms::owner_all);
    CHECK(renamed.error == std::errc::permission_denied);
    CHECK(renamed.problem == "Cannot rename a.txt: Permission denied");
    CHECK(made.error == std::errc::permission_denied);
}

TEST_CASE("text field: typing, selecting, deleting, by characters and by words") {
    TextField field{"photo.ORF"};
    CHECK(field.caret() == 9);
    field.select(0, 5);
    CHECK(selected(field) == "photo");
    CHECK(field.key(typed("lake")));  // replaces the selection
    CHECK(field.text() == "lake.ORF");
    CHECK(field.caret() == 4);

    CHECK(field.key(key(XKB_KEY_End)));
    CHECK(field.key(key(XKB_KEY_Left, {.shift = true})));
    CHECK(selected(field) == "F");
    CHECK(field.key(key(XKB_KEY_Left)));  // collapses to the selection's start
    CHECK(field.caret() == 7);
    CHECK(field.key(key(XKB_KEY_BackSpace)));
    CHECK(field.text() == "lake.OF");
    CHECK(field.key(key(XKB_KEY_Home)));
    CHECK(field.key(key(XKB_KEY_Delete)));
    CHECK(field.text() == "ake.OF");

    // Words end at spaces, dots, dashes, underscores.
    field.set_text("my trip_2026.jpg");
    CHECK(field.key(key(XKB_KEY_Left, {.ctrl = true})));
    CHECK(field.caret() == 13);  // before "jpg"
    CHECK(field.key(key(XKB_KEY_Left, {.ctrl = true})));
    CHECK(field.caret() == 8);  // before "2026"
    CHECK(field.key(key(XKB_KEY_BackSpace, {.ctrl = true})));
    CHECK(field.text() == "my 2026.jpg");
    CHECK(field.key(key(XKB_KEY_Right, {.ctrl = true, .shift = true})));
    CHECK(selected(field) == "2026");
    CHECK(field.key(key(XKB_KEY_a, {.ctrl = true})));
    CHECK(selected(field) == "my 2026.jpg");

    // UTF-8: one step is one character, never half of one.
    field.set_text("caffè");
    CHECK(field.key(key(XKB_KEY_BackSpace)));
    CHECK(field.text() == "caff");
    field.set_text("è");
    CHECK(field.key(key(XKB_KEY_Left)));
    CHECK(field.caret() == 0);
    field.select(1, 2);  // inside the character: moved back to its start
    CHECK(field.selection() == std::pair<std::size_t, std::size_t>{0, 2});

    // Not its keys; no control characters typed.
    CHECK_FALSE(field.key(key(XKB_KEY_Return)));
    CHECK_FALSE(field.key(key(XKB_KEY_Escape, {}, "\x1b")));
    CHECK_FALSE(field.key(key(XKB_KEY_c, {.ctrl = true}, "c")));
}

TEST_CASE("text field: a double click selects all, and no drag follows it") {
    using Kind = PointerEvent::Kind;
    TextField field{"P1.ORF"};
    field.press(pointer(Kind::press, 0.0F, 0.0F, 2));
    CHECK(selected(field) == "P1.ORF");
    CHECK_FALSE(field.dragging());
    CHECK_FALSE(field.drag(pointer(Kind::motion, 0.0F, 0.0F)));
    CHECK(selected(field) == "P1.ORF");
    // Only the left button drags.
    PointerEvent right = pointer(Kind::press, 0.0F, 0.0F);
    right.button = PointerButton::right;
    field.press(right);
    CHECK_FALSE(field.dragging());
}

TEST_CASE("text field: a press puts the caret; Shift+press and a drag select up to the pointer") {
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen(400, 60);
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    TextField field{"holiday.jpg"};
    const nordend::ui::Rect box{10.0F, 10.0F, 300.0F, 28.0F};
    renderer.begin_frame(400, 60, 1.0F, {});
    field.draw(renderer, box, 14.0F, nordend::ui::FieldColors{});
    renderer.end_frame();
    using Kind = PointerEvent::Kind;
    const float start = box.x + 1.0F;
    const float end = box.right() - 1.0F;
    const float y = box.y + 10.0F;

    // A press past the text: the caret at its end; a drag back to the start selects it all.
    field.press(pointer(Kind::press, end, y));
    CHECK(field.caret() == 11);
    CHECK(field.dragging());
    CHECK(field.drag(pointer(Kind::motion, start, y)));
    CHECK(selected(field) == "holiday.jpg");
    CHECK(field.drag(pointer(Kind::release, start, y)));
    CHECK_FALSE(field.dragging());
    CHECK_FALSE(field.drag(pointer(Kind::motion, end, y)));  // the button is up
    CHECK(selected(field) == "holiday.jpg");

    // Shift+press: from the caret to the pointer.
    field.press(pointer(Kind::press, start, y));
    CHECK(field.drag(pointer(Kind::release, start, y)));
    CHECK(selected(field).empty());
    field.press(pointer(Kind::press, end, y, 1, true));
    CHECK(selected(field) == "holiday.jpg");
    CHECK(field.drag(pointer(Kind::release, end, y)));

    // A drag to the middle; leaving the window ends it.
    field.press(pointer(Kind::press, start, y));
    CHECK(field.drag(pointer(Kind::motion, box.x + 40.0F, y)));
    CHECK(field.caret() > 0);
    CHECK(field.caret() < 11);
    CHECK(selected(field) == field.text().substr(0, field.caret()));
    CHECK_FALSE(field.drag({.kind = Kind::leave}));
    CHECK_FALSE(field.dragging());
}

namespace {

// root/{alpha/, P1.ORF, P1.ORF.xmp, P1_01.ORF.xmp, notes.txt}
struct BrowserFixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    std::vector<std::pair<std::string, bool>> messages;
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    BrowserFixture() {
        fs::create_directories(root / "alpha");
        for (const char* const name : {"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "notes.txt"}) {
            std::ofstream{root / name} << name;
        }
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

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

    std::string cursor() {
        const nordend::fs::Entry* entry = folder()->cursor_entry();
        return entry == nullptr ? std::string{} : entry->name;
    }

    // The editor closed after a rename, and the cursor landed on name.
    bool renamed_to(const std::string& name) {
        return run_until(loop, [&] { return !browser.name_editor().active() && cursor() == name; });
    }
};

}  // namespace

TEST_CASE("text field: Ctrl+Z undoes edits, Ctrl+Shift+Z redoes them") {
    TextField field{"P1.ORF"};
    field.select(0, 2);
    CHECK_FALSE(field.undo());  // nothing done yet
    // Typed over the selection, one character after another: one edit.
    for (const char* c : {"L", "a", "k", "e"}) {
        CHECK(field.key(typed(c)));
    }
    CHECK(field.text() == "Lake.ORF");
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "P1.ORF");
    CHECK(selected(field) == "P1");  // the selection as it was
    CHECK(field.key(key(XKB_KEY_Z, {.ctrl = true, .shift = true})));
    CHECK(field.text() == "Lake.ORF");
    CHECK(field.caret() == 4);

    // Removing characters one after another: one edit; moving the caret starts another.
    CHECK(field.key(key(XKB_KEY_BackSpace)));
    CHECK(field.key(key(XKB_KEY_BackSpace)));
    CHECK(field.text() == "La.ORF");
    CHECK(field.key(key(XKB_KEY_End)));
    CHECK(field.key(typed("x")));
    CHECK(field.text() == "La.ORFx");
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "La.ORF");
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "Lake.ORF");

    // A paste is one edit; a new edit forgets what could be redone.
    field.select(0, 4);
    field.insert("Lago di Como");
    CHECK(field.text() == "Lago di Como.ORF");
    CHECK(field.undo());
    CHECK(field.text() == "Lake.ORF");
    CHECK(field.key(typed("y")));
    CHECK_FALSE(field.redo());
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));  // nothing left is still a key it uses
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "P1.ORF");

    // A new text: nothing to undo.
    field.set_text("other");
    CHECK_FALSE(field.undo());
}

TEST_CASE("text field: the selection copied and cut, one edit to undo") {
    TextField field{"caffè.jpg"};
    CHECK(field.selected_text().empty());
    CHECK(field.cut().empty());  // nothing selected: nothing done, nothing to undo
    CHECK(field.text() == "caffè.jpg");
    CHECK_FALSE(field.undo());

    field.select(3, 6);
    CHECK(field.selected_text() == "fè");
    CHECK(field.text() == "caffè.jpg");
    CHECK(field.cut() == "fè");
    CHECK(field.text() == "caf.jpg");
    CHECK(field.caret() == 3);
    CHECK(field.selection() == std::pair<std::size_t, std::size_t>{3, 3});
    CHECK(field.key(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "caffè.jpg");
    CHECK(selected(field) == "fè");  // the selection as it was
    CHECK(field.redo());
    CHECK(field.text() == "caf.jpg");

    // Whole characters, never half of one.
    field.set_text("caffè.jpg");
    field.select(5, 10);  // inside "è": moved back to its start
    CHECK(field.selected_text() == "è.jpg");
}

TEST_CASE("browser: F2 renames in place, the extension left out, sidecars along") {
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::grid, Browser::Mode::details}) {
        BrowserFixture f;
        f.browser.open(f.root);
        f.browser.set_mode(mode);
        REQUIRE(f.settle());
        f.folder()->select_name("P1.ORF");
        REQUIRE(f.settle());

        CHECK(f.press(key(XKB_KEY_F2)));
        nordend::views::NameEditor& editor = f.browser.name_editor();
        REQUIRE(editor.active());
        CHECK(selected(editor.field()) == "P1");
        // Every key is the field's meanwhile: Space, Ctrl+2 and arrows do not reach the view.
        CHECK(f.press(key(XKB_KEY_space, {}, " ")));
        CHECK(f.press(key(XKB_KEY_2, {.ctrl = true})));
        CHECK(f.browser.mode() == mode);
        CHECK_FALSE(f.browser.quick_look().is_open());
        CHECK(editor.field().text() == " .ORF");
        CHECK(f.press(key(XKB_KEY_Home)));
        CHECK(f.press(key(XKB_KEY_Delete)));
        CHECK(f.press(typed("Lake")));
        CHECK(f.press(key(XKB_KEY_Return)));
        REQUIRE(f.renamed_to("Lake.ORF"));
        CHECK(f.browser.status_bar().message() == "Renamed Lake.ORF with 2 darktable sidecars");
        CHECK(listing(f.root) == std::vector<std::string>{"Lake.ORF", "Lake.ORF.xmp",
                                                          "Lake_01.ORF.xmp", "alpha", "notes.txt"});
    }
}

TEST_CASE("browser: a refused name keeps the field; Escape leaves everything as it was") {
    BrowserFixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());
    f.folder()->select_name("notes.txt");
    REQUIRE(f.settle());
    nordend::views::NameEditor& editor = f.browser.name_editor();

    CHECK(f.press(key(XKB_KEY_F2)));
    CHECK(f.press(key(XKB_KEY_a, {.ctrl = true})));
    CHECK(f.press(typed("a/b")));
    CHECK(f.press(key(XKB_KEY_Return)));  // refused at once
    CHECK(editor.active());
    CHECK_FALSE(editor.busy());
    CHECK(f.browser.status_bar().message() == "A name cannot contain /");

    CHECK(f.press(key(XKB_KEY_a, {.ctrl = true})));
    CHECK(f.press(typed("P1.ORF")));
    CHECK(f.press(key(XKB_KEY_KP_Enter)));  // taken: the worker says so, the field stays
    REQUIRE(run_until(f.loop, [&] { return !editor.busy(); }));
    CHECK(editor.active());
    CHECK(f.browser.status_bar().message() == "P1.ORF already exists");

    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(editor.active());
    CHECK(f.cursor() == "notes.txt");
    CHECK(fs::exists(f.root / "notes.txt"));

    // Enter on an unchanged name just closes.
    CHECK(f.press(key(XKB_KEY_F2)));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(editor.active());
}

TEST_CASE("browser: Ctrl+Shift+N makes a folder and edits its name") {
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::grid, Browser::Mode::details}) {
        BrowserFixture f;
        f.browser.open(f.root);
        f.browser.set_mode(mode);
        REQUIRE(f.settle());
        f.folder()->select_name("notes.txt");
        REQUIRE(f.settle());
        nordend::views::NameEditor& editor = f.browser.name_editor();

        CHECK(f.press(key(XKB_KEY_N, {.ctrl = true, .shift = true})));
        REQUIRE(run_until(f.loop, [&] { return editor.active(); }));
        CHECK(fs::is_directory(f.root / "New Folder"));
        CHECK(selected(editor.field()) == "New Folder");  // all of it: a folder has no extension
        CHECK(f.press(typed("Trip.2026")));
        CHECK(f.press(key(XKB_KEY_Return)));
        REQUIRE(f.renamed_to("Trip.2026"));
        CHECK(fs::is_directory(f.root / "Trip.2026"));

        // Again: the editor's Escape keeps the name it was given.
        CHECK(f.press(key(XKB_KEY_n, {.ctrl = true, .shift = true})));
        REQUIRE(run_until(f.loop, [&] { return editor.active(); }));
        CHECK(f.press(key(XKB_KEY_Escape)));
        CHECK(fs::is_directory(f.root / "New Folder"));
        REQUIRE(run_until(f.loop, [&] { return f.cursor() == "New Folder"; }));
    }
}

TEST_CASE("browser: F2 edits the selected entry, not the cursor's left on another") {
    BrowserFixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());
    // Ctrl+clicks can leave the cursor on an entry no longer selected.
    f.folder()->select_name("notes.txt");
    const auto& list = f.folder()->entries();
    const auto alpha = std::ranges::find(list, "alpha", &ops::Entry::name);
    REQUIRE(alpha != list.end());
    f.folder()->set_cursor(static_cast<std::size_t>(alpha - list.begin()),
                           nordend::views::SelectMode::keep);
    REQUIRE(f.cursor() == "alpha");

    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.browser.name_editor().field().text() == "notes.txt");
    CHECK(f.cursor() == "notes.txt");
    CHECK(f.folder()->selected_names() == std::vector<std::string>{"notes.txt"});
}

TEST_CASE(
    "browser: F2 with nothing under the cursor, and in the sidebar off a bookmark, does "
    "nothing") {
    BrowserFixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::grid);
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_F2)));  // the shortcut, with no entry to rename
    CHECK_FALSE(f.browser.name_editor().active());
    f.folder()->select_name("notes.txt");
    REQUIRE(f.settle());
    f.browser.sidebar().set_focused(true);
    // The sidebar's own key now (it renames bookmarks): taken, and never the view's rename.
    CHECK(f.press(key(XKB_KEY_F2)));
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK_FALSE(f.browser.sidebar().renaming());
}

TEST_CASE(
    "browser: in the name's field a drag selects, past the field too, until the button is up") {
    const std::unique_ptr<nordend::ui::Offscreen> gl = offscreen(1000, 700);
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    BrowserFixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());
    f.folder()->select_name("notes.txt");
    CHECK(f.press(key(XKB_KEY_F2)));
    const TextField& field = f.browser.name_editor().field();
    const auto draw = [&] {
        renderer.begin_frame(1000, 700, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, 1000.0F, 700.0F}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    draw();
    const nordend::ui::Rect box = field.bounds();
    REQUIRE_FALSE(box.empty());
    const auto send = [&f](const PointerEvent& event) {
        f.browser.pointer(event, Browser::Clock::now());
    };
    using Kind = PointerEvent::Kind;
    const float y = box.y + (box.height / 2.0F);

    // From the start of the name to well past it, over the view.
    send(pointer(Kind::press, box.x + 1.0F, y));
    CHECK(field.caret() == 0);
    send(pointer(Kind::motion, box.right() + 200.0F, y + 100.0F));
    CHECK(selected(field) == "notes.txt");
    CHECK(f.browser.name_editor().active());
    send(pointer(Kind::release, box.right() + 200.0F, y + 100.0F));
    CHECK_FALSE(field.dragging());
    send(pointer(Kind::motion, box.x + 1.0F, y));  // the button is up: nothing changes
    CHECK(selected(field) == "notes.txt");

    // Shift+click, then a double click.
    send(pointer(Kind::press, box.x + 1.0F, y));
    send(pointer(Kind::release, box.x + 1.0F, y));
    CHECK(selected(field).empty());
    send(pointer(Kind::press, box.right() - 1.0F, y, 1, true));
    send(pointer(Kind::release, box.right() - 1.0F, y));
    CHECK(selected(field) == "notes.txt");
    send(pointer(Kind::press, box.x + 1.0F, y));
    send(pointer(Kind::release, box.x + 1.0F, y));
    send(pointer(Kind::press, box.x + 20.0F, y, 2));
    send(pointer(Kind::release, box.x + 20.0F, y, 2));
    CHECK(selected(field) == "notes.txt");
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE("folder: renaming an entry to a hidden name drops it from selection, cursor and anchor") {
    BrowserFixture f;
    f.browser.set_show_hidden(false);
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(f.settle());

    std::shared_ptr<Folder> folder = f.folder();
    REQUIRE(folder != nullptr);
    const auto has = [&folder](std::string_view name) {
        return std::ranges::any_of(folder->entries(),
                                   [name](const auto& entry) { return entry.name == name; });
    };

    // Select alpha and notes.txt, with cursor and anchor on notes.txt.
    folder->select_name("alpha");
    const auto notes_it =
        std::ranges::find(folder->entries(), "notes.txt", &nordend::fs::Entry::name);
    REQUIRE(notes_it != folder->entries().end());
    folder->set_cursor(static_cast<std::size_t>(notes_it - folder->entries().begin()),
                       nordend::views::SelectMode::toggle);
    REQUIRE(folder->selected_count() == 2);
    REQUIRE(folder->is_selected("notes.txt"));
    REQUIRE(f.cursor() == "notes.txt");

    // Rename notes.txt to a dotfile while hidden files are off: drops out of selection and cursor.
    fs::rename(f.root / "notes.txt", f.root / ".notes.txt");
    REQUIRE(run_until(f.loop, [&] { return !has("notes.txt"); }));
    CHECK_FALSE(folder->is_selected(".notes.txt"));
    CHECK(folder->selected_names() == std::vector<std::string>{"alpha"});
    CHECK(folder->cursor_entry() == nullptr);

    // Anchor must also be cleared: extending to another entry after showing hidden files must not
    // pull .notes.txt back into the selection.
    f.browser.set_show_hidden(true);
    REQUIRE(run_until(f.loop, [&] { return has(".notes.txt"); }));
    CHECK_FALSE(folder->is_selected(".notes.txt"));
    folder->set_cursor(folder->entries().size() - 1, nordend::views::SelectMode::extend);
    CHECK_FALSE(folder->is_selected(".notes.txt"));

    // Renaming to a visible name still keeps cursor and selection.
    f.browser.set_show_hidden(false);
    REQUIRE(run_until(f.loop, [&] { return !has(".notes.txt"); }));
    folder->select_name("P1.ORF");
    fs::rename(f.root / "P1.ORF", f.root / "Lake.ORF");
    REQUIRE(run_until(f.loop, [&] { return has("Lake.ORF"); }));
    CHECK(folder->is_selected("Lake.ORF"));
    CHECK(f.cursor() == "Lake.ORF");

    // With an active filter (only .ORF files), a held name that does not match the filter stays
    // visible, selected and under the cursor.
    folder->set_only([](const nordend::fs::Entry& entry) {
        return entry.is_directory() || entry.name.ends_with(".ORF");
    });
    REQUIRE(folder->filtered());
    folder->select_name("Lake.ORF");
    folder->hold_name("held.txt");
    fs::rename(f.root / "Lake.ORF", f.root / "held.txt");
    REQUIRE(run_until(f.loop, [&] { return has("held.txt"); }));
    CHECK(folder->is_selected("held.txt"));
    CHECK(f.cursor() == "held.txt");
}
