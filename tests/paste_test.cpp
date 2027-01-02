#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "nordend/views/shortcuts.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Folder;
using nordend::views::Shortcut;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace scope = nordend::views::scope;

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
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

// root/{photos/{P1.ORF, P1.ORF.xmp, P2.ORF}, album/{P2.ORF}}, shown in the details.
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
        fs::create_directories(root / "photos");
        fs::create_directories(root / "album");
        for (const char* name : {"photos/P1.ORF", "photos/P1.ORF.xmp", "photos/P2.ORF"}) {
            std::ofstream{root / name} << name;
        }
        std::ofstream{root / "album" / "P2.ORF"} << "album's own";
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    std::shared_ptr<Folder> folder() { return browser.details().folder(); }

    // folder shown, these selected.
    void show(const fs::path& folder_path, const Names& selected) {
        browser.open(folder_path);
        browser.set_mode(Browser::Mode::details);  // after open: a mode needs a folder
        REQUIRE(settle());
        if (selected.empty()) {
            return;
        }
        folder()->select_name(selected.front());
        for (std::size_t i = 1; i < selected.size(); ++i) {
            const auto& entries = folder()->entries();
            const auto it = std::ranges::find(entries, selected[i], &nordend::fs::Entry::name);
            REQUIRE(it != entries.end());
            folder()->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                                 nordend::views::SelectMode::toggle);
        }
    }
};

}  // namespace

TEST_CASE("paste: Ctrl+C then Ctrl+V copies, sidecars along, and selects what arrived") {
    Fixture f;
    f.show(f.root / "photos", {"P1.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.browser.status_bar().message() == "Ctrl+V copies “P1.ORF” where you want them");
    CHECK(f.browser.cut_marks().names.empty());

    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.root / "photos") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.browser.status_bar().message().starts_with("Copied 2 files ("));
    CHECK_FALSE(f.browser.status_bar().transfer().has_value());
    REQUIRE(run_until(f.loop, [&] { return f.folder()->cursor_entry() != nullptr; }));
    CHECK(f.folder()->cursor_entry()->name == "P1.ORF");

    // Pasting again: the copy stays in the clipboard; in its own folder it keeps both.
    f.show(f.root / "photos", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "photos") ==
          Names{"P1 2.ORF", "P1 2.ORF.xmp", "P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

TEST_CASE("paste: Ctrl+X fades, Escape keeps them, Ctrl+V moves once") {
    Fixture f;
    f.show(f.root / "photos", {"P1.ORF"});
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(f.browser.cut_marks().names.contains("P1.ORF"));
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK(f.browser.cut_marks().names.empty());
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    CHECK(f.browser.status_bar().message() == "Nothing to paste: Ctrl+C or Ctrl+X first");

    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    CHECK(f.browser.cut_marks().names.empty());  // on its way: nothing left to move
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.root / "photos") == Names{"P2.ORF"});
    CHECK(f.browser.status_bar().message() == "Moved 2 files");
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    CHECK(f.browser.status_bar().message() == "Nothing to paste: Ctrl+C or Ctrl+X first");
}

TEST_CASE("paste: a taken name asks; skip, replace, both for the rest, stop") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    const auto paste_into_album = [&](const Names& names) {
        f.show(f.root / "photos", names);
        CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
        f.show(f.root / "album", {});
        CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
        REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
        CHECK(dialog.conflict().name == names.front());  // the first name taken
    };

    paste_into_album({"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_space)));  // the card takes every key; nothing else happens
    CHECK_FALSE(f.browser.quick_look().is_open());
    CHECK(f.press(key(XKB_KEY_s)));
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "P2.ORF") == "album's own");

    paste_into_album({"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "P2.ORF") == "photos/P2.ORF");

    // Both names taken now: "for the rest" answers the second without asking.
    std::ofstream{f.root / "album" / "P1.ORF"} << "album's P1";
    paste_into_album({"P1.ORF", "P2.ORF"});
    CHECK(f.press(key(XKB_KEY_a)));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    CHECK_FALSE(dialog.is_open());
    CHECK(listing(f.root / "album") ==
          Names{"P1 2.ORF", "P1 2.ORF.xmp", "P1.ORF", "P2 2.ORF", "P2.ORF"});

    paste_into_album({"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_Escape)));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "Stopped: 0 files copied so far");
}

TEST_CASE("paste: Merge for the rest merges folders; the files inside are still asked") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    for (const char* folder : {"one", "two"}) {
        fs::create_directories(f.root / "photos" / folder);
        fs::create_directories(f.root / "album" / folder);
        std::ofstream{f.root / "photos" / folder / "x.jpg"} << "new";
        std::ofstream{f.root / "album" / folder / "x.jpg"} << "old";
    }
    f.show(f.root / "photos", {"one", "two"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(dialog.conflict().name == "one");
    CHECK(f.press(key(XKB_KEY_a)));
    CHECK(f.press(key(XKB_KEY_r)));  // merge, for the rest
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(dialog.conflict().name == "x.jpg");  // one/x.jpg: asked all the same
    CHECK(f.press(key(XKB_KEY_s)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(dialog.conflict().name == "x.jpg");  // two merged without a question, its x.jpg asked
    CHECK(dialog.conflict().destination == f.root / "album" / "two");
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "one" / "x.jpg") == "old");
    CHECK(read_file(f.root / "album" / "two" / "x.jpg") == "new");
}

TEST_CASE("paste: Shift+Escape stops a transfer on its way, and says when there is none") {
    Fixture f;
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_Escape, {.shift = true})));
    CHECK(f.browser.status_bar().message() == "Nothing is being copied, moved or deleted");

    // A copy held on a question: the card put away unanswered, the transfer still waits.
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    f.show(f.root / "photos", {"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    dialog.close();
    CHECK(f.browser.loading());
    CHECK(f.press(key(XKB_KEY_Escape, {.shift = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "Stopped: 0 files copied so far");
    CHECK(read_file(f.root / "album" / "P2.ORF") == "album's own");
}

TEST_CASE("paste: every key listed for the question works on it") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    for (const Shortcut& shortcut : nordend::views::shortcuts()) {
        if ((shortcut.scope & scope::kConflict) == 0) {
            continue;
        }
        for (const xkb_keysym_t keysym : shortcut.keysyms) {
            if (keysym == XKB_KEY_NoSymbol) {
                continue;
            }
            f.show(f.root / "photos", {"P2.ORF"});
            CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
            f.show(f.root / "album", {});
            CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
            REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
            CHECK(f.press(key(keysym, shortcut.modifiers)));
            if (dialog.is_open()) {  // "for the rest" only ticks the box
                CHECK(f.press(key(XKB_KEY_s)));
            }
            REQUIRE(f.settle());
        }
    }
}

TEST_CASE("paste: what arrives does not take the selection from what was chosen meanwhile") {
    Fixture f;
    f.show(f.root / "photos", {"P1.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    f.folder()->select_name("P2.ORF");
    REQUIRE(f.settle());
    REQUIRE(run_until(f.loop, [&] { return f.folder()->entries().size() == 3; }));
    CHECK(f.folder()->selected_names() == Names{"P2.ORF"});
}

TEST_CASE("paste: the question does not take what is being typed for an answer") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    std::ofstream{f.root / "album" / "P1.ORF"} << "album's P1";
    std::ofstream{f.root / "album" / "notes.txt"} << "notes";
    f.show(f.root / "photos", {"P1.ORF", "P2.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {"notes.txt"});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));

    auto now = Browser::Clock::now();
    const auto type = [&](char letter, std::chrono::milliseconds after, bool repeat = false) {
        KeyEvent event = key(static_cast<xkb_keysym_t>(letter));
        event.text = std::string{letter};
        event.repeat = repeat;
        now += after;
        CHECK(f.browser.key(event, now));
    };
    const auto opened = [&] { return run_until(f.loop, [&] { return dialog.is_open(); }); };

    SUBCASE("in a field: its keys until it closes") {
        CHECK(f.press(key(XKB_KEY_F2)));
        REQUIRE(f.browser.name_editor().active());
        REQUIRE(opened());
        now = Browser::Clock::now();
        type('a', 2s);
        type('r', 2s);
        CHECK(f.browser.name_editor().field().text().starts_with("ar"));
        CHECK(f.press(key(XKB_KEY_Escape)));
        CHECK_FALSE(f.browser.name_editor().active());
    }
    SUBCASE("in the folder: letters that go on are dropped") {
        REQUIRE(opened());
        now = Browser::Clock::now();
        type('a', 50ms);  // the card has only just opened
        type('r', 300ms);
        type('r', 300ms);
        type('r', 2s, true);  // held down
    }
    REQUIRE(dialog.is_open());
    CHECK(read_file(f.root / "album" / "P1.ORF") == "album's P1");

    // After a pause they answer, one card right after the other.
    type('s', 2s);
    REQUIRE(opened());
    CHECK(dialog.conflict().name == "P2.ORF");
    type('s', 100ms);
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "P1.ORF") == "album's P1");
    CHECK(read_file(f.root / "album" / "P2.ORF") == "album's own");
}

TEST_CASE("paste: the question answers S pressed again and again") {
    Fixture f;
    f.show(f.root / "photos", {"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
    KeyEvent skip = key(XKB_KEY_s);
    skip.text = "s";
    auto now = Browser::Clock::now();
    for (int i = 0; i < 2; ++i) {
        now += 500ms;
        CHECK(f.browser.key(skip, now));
    }
    CHECK_FALSE(f.browser.conflict_dialog().is_open());
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "P2.ORF") == "album's own");
}

TEST_CASE("paste: the question waits while Delete Permanently is asked") {
    Fixture f;
    f.show(f.root / "photos", {"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.show(f.root / "album", {"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    REQUIRE(f.browser.confirm_dialog().is_open());
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
    CHECK(f.browser.status_bar().message() == "A file operation waits for your answer");
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    REQUIRE(f.browser.conflict_dialog().is_open());
    CHECK(f.press(key(XKB_KEY_s)));
    REQUIRE(f.settle());
    CHECK(read_file(f.root / "album" / "P2.ORF") == "album's own");
}

TEST_CASE("paste: in Save As the question comes before the name field") {
    for (const xkb_keysym_t answer : {xkb_keysym_t{XKB_KEY_Return}, xkb_keysym_t{XKB_KEY_Escape}}) {
        CAPTURE(answer);
        Fixture f;
        int ended = 0;
        Browser::Pick pick;
        pick.save = true;
        pick.name = "new.txt";
        f.browser.set_pick(
            std::move(pick), [&](const Browser::Picked& /*picked*/) { ++ended; }, [&] { ++ended; });
        f.show(f.root / "photos", {});
        REQUIRE(f.browser.pick_bar().name_focused());
        nordend::fs::Conflict conflict;
        conflict.name = "P2.ORF";
        conflict.destination = f.root / "album";
        f.browser.conflict_dialog().open(conflict, "album", [](auto&&...) {});
        CHECK(f.press(key(answer)));
        CHECK_FALSE(f.browser.conflict_dialog().is_open());
        REQUIRE(f.settle());
        CHECK(ended == 0);
    }
}

TEST_CASE("paste: holding Ctrl+V pastes once in a view and still repeats in a text field") {
    const std::string text = "hello";
    int receives = 0;
    Fixture f;
    f.browser.set_system_clipboard(
        {.offer = {},
         .clear = {},
         .owned = [] { return false; },
         .generation = [] { return std::uint64_t{1}; },
         .types = [] { return Names{std::string{nordend::views::kText}}; },
         .read =
             [&](const std::string& /*type*/, nordend::views::SystemClipboard::Done done) {
                 f.loop.post([done = std::move(done), text] { done(text); });
             },
         .receive =
             [&](const std::string& /*type*/) {
                 ++receives;
                 std::array<int, 2> fds{-1, -1};
                 REQUIRE(pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) == 0);
                 const auto [reader, writer] = fds;
                 CHECK(write(writer, text.data(), text.size()) ==
                       static_cast<ssize_t>(text.size()));
                 close(writer);
                 return reader;
             }});

    const KeyEvent paste = key(XKB_KEY_v, {.ctrl = true});
    KeyEvent repeat = paste;
    repeat.repeat = true;

    f.show(f.root / "album", {});
    CHECK(f.press(paste));
    for (int i = 0; i < 3; ++i) {
        CHECK(f.press(repeat));
    }
    REQUIRE(f.settle());
    CHECK(receives == 1);
    CHECK(listing(f.root / "album") == Names{"P2.ORF", "Pasted text.txt"});
    CHECK(read_file(f.root / "album" / "Pasted text.txt") == text);

    // Quick Look ignores repeated Ctrl+V too, without closing or passing it to the view.
    f.show(f.root / "album", {"Pasted text.txt"});
    CHECK(f.press(key(XKB_KEY_space)));
    REQUIRE(f.browser.quick_look().is_open());
    CHECK(f.press(repeat));
    CHECK(f.browser.quick_look().is_open());
    CHECK(receives == 1);
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.quick_look().is_open());

    // Text fields still repeat Ctrl+V, including Save As (checked after Quick Look in take_key).
    Browser::Pick pick;
    pick.save = true;
    pick.name = "new.txt";
    f.browser.set_pick(std::move(pick), [](const Browser::Picked& /*picked*/) {}, [] {});
    f.show(f.root / "album", {});
    REQUIRE(f.browser.pick_bar().name_focused());
    CHECK(f.press(paste));
    CHECK(f.press(repeat));
    REQUIRE(f.settle());
    CHECK(f.browser.pick_bar().name() == "hellohello.txt");
    CHECK(receives == 1);
    CHECK(listing(f.root / "album") == Names{"P2.ORF", "Pasted text.txt"});
}
