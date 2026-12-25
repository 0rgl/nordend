// The file chooser's side in Nordend (ROADMAP 4b): filters (fs::FileFilterMatch), what a listing
// leaves out for them (Listing::set_only), and the Browser choosing files and folders.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/entry.hpp"
#include "nordend/fs/file_filter.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/command_palette.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/pick_bar.hpp"
#include "nordend/views/status_bar.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::Entry;
using nordend::fs::EntryKind;
using nordend::fs::FileFilter;
using nordend::fs::FileFilterMatch;
using nordend::fs::MimeDatabase;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace stdfs = std::filesystem;

namespace {

const std::shared_ptr<const MimeDatabase>& mime() {
    static const std::shared_ptr<const MimeDatabase> kDatabase = MimeDatabase::load();
    return kDatabase;
}

// An entry as the loader makes it: the type from its name when the name decides it.
Entry file(std::string name) {
    Entry entry;
    entry.name = std::move(name);
    entry.kind = EntryKind::file;
    const MimeDatabase::NameMatch match = mime()->by_name(entry.name);
    (match.certain ? entry.mime : entry.name_guess) = match.mime;
    return entry;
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

std::vector<std::string> names(const Folder& folder) {
    std::vector<std::string> out;
    for (const Entry& entry : folder.entries()) {
        out.push_back(entry.name);
    }
    return out;
}

// The save bar's name field as last drawn: where the bar shows a text cursor.
nordend::ui::Rect name_field(const nordend::views::PickBar& bar, float width, float height) {
    float left = width;
    float right = 0.0F;
    float top = height;
    float bottom = 0.0F;
    for (float y = 0.0F; y < height; y += 2.0F) {
        for (float x = 0.0F; x < width; x += 2.0F) {
            if (bar.editable_at(x, y)) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
        }
    }
    return {left, top, right - left, bottom - top};
}

struct Fixture {
    TempDir dir;
    stdfs::path root = dir.path / "root";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    std::vector<std::vector<stdfs::path>> chosen;
    std::vector<std::optional<std::size_t>> filters;
    std::vector<std::vector<std::pair<std::string, std::string>>> choices;
    int cancelled = 0;

    Fixture() {
        stdfs::create_directories(root / "photos");
        for (const char* name : {"a.jpg", "B.JPG", "notes.txt", "main.cpp", "data-0001"}) {
            std::ofstream{root / name} << "x";
        }
    }

    void pick(Browser::Pick options) {
        browser.set_pick(
            std::move(options),
            [this](Browser::Picked picked) {
                chosen.push_back(std::move(picked.paths));
                filters.push_back(picked.filter);
                choices.push_back(std::move(picked.choices));
            },
            [this] { ++cancelled; });
        browser.columns().open(root);
        REQUIRE(run_until(loop, [this] { return !browser.loading(); }));
    }

    [[nodiscard]] std::shared_ptr<Folder> shown() { return browser.columns().focused_folder(); }

    void press(xkb_keysym_t key, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = key;
        event.modifiers = modifiers;
        browser.key(event, Browser::Clock::now());
    }

    // Typing into what has the keyboard, a character at a time.
    void type(std::string_view text) {
        for (const char c : text) {
            nordend::ui::KeyEvent event;
            event.keysym = static_cast<unsigned char>(c);
            event.text = std::string(1, c);
            browser.key(event, Browser::Clock::now());
        }
    }

    // The cursor onto name, alone.
    void cursor_on(const std::string& name) {
        shown()->select_name(name);
        REQUIRE(shown()->cursor_entry() != nullptr);
    }
};

const FileFilter kImages{.label = "Images", .globs = {"*.jpg"}, .types = {}};
const FileFilter kText{.label = "Text", .globs = {}, .types = {"text/plain"}};

}  // namespace

TEST_CASE("pick filter: globs without case, types with their subtypes, by the name alone") {
    const FileFilterMatch jpg{kImages, mime()};
    CHECK(jpg.passes(file("a.jpg")));
    CHECK(jpg.passes(file("B.JPG")));  // as in GTK 4
    CHECK_FALSE(jpg.passes(file("a.jpeg")));

    const FileFilterMatch text{kText, mime()};
    CHECK(text.passes(file("notes.txt")));
    CHECK(text.passes(file("main.cpp")));  // text/x-c++src is a text/plain
    CHECK_FALSE(text.passes(file("a.jpg")));
    CHECK(text.passes(file("README")));           // README* is text/x-readme, a text/plain
    CHECK_FALSE(text.passes(file("data-0001")));  // nothing in the name: octet-stream

    // Empty files carry application/x-zerosize from read_directory; filter them by name.
    CHECK(text.passes(
        {.name = "notes.txt", .size = 0, .mime = nordend::fs::MimeDatabase::kZeroSize}));
    CHECK_FALSE(
        text.passes({.name = "empty", .size = 0, .mime = nordend::fs::MimeDatabase::kZeroSize}));

    const FileFilterMatch images{{.label = "Images", .globs = {}, .types = {"image/*"}}, mime()};
    CHECK(images.passes(file("a.jpg")));
    CHECK(images.passes(file("P1010001.ORF")));  // image/x-olympus-orf
    CHECK_FALSE(images.passes(file("notes.txt")));

    const FileFilterMatch all{{.label = "All", .globs = {"*"}, .types = {}}, mime()};
    CHECK(all.passes(file("data-0001")));
    const FileFilterMatch every_type{{.label = "All", .globs = {}, .types = {"*/*"}}, mime()};
    CHECK(every_type.passes(file("data-0001")));
    // A type the database does not know matches nothing, without failing.
    const FileFilterMatch unknown{{.label = "?", .globs = {}, .types = {"x-no/such"}}, mime()};
    CHECK_FALSE(unknown.passes(file("a.jpg")));
}

TEST_CASE("listing: only what a filter passes, the rest kept aside and back when it changes") {
    nordend::fs::Listing listing;
    listing.add({file("a.jpg"), file("notes.txt"), file(".hidden.jpg")});
    auto moved = listing.set_only([](const Entry& entry) { return entry.name.ends_with(".jpg"); });
    CHECK(moved.hidden == std::vector<std::string>{"notes.txt"});
    REQUIRE(listing.entries().size() == 2);
    // Hidden files keep their own rule on top.
    listing.set_filter(false, {});
    REQUIRE(listing.entries().size() == 1);
    CHECK(listing.entries()[0].name == "a.jpg");
    // A new entry follows the filter as it arrives.
    listing.add({file("b.txt"), file("c.jpg")});
    CHECK(listing.entries().size() == 2);
    moved = listing.set_only({});
    std::ranges::sort(moved.shown);  // kept aside in no order
    CHECK(moved.shown == std::vector<std::string>{"b.txt", "notes.txt"});
    CHECK(listing.entries().size() == 4);
}

TEST_CASE("listing: with hidden files shown, a new entry still follows the filter") {
    nordend::fs::Listing listing;
    listing.set_only([](const Entry& entry) { return entry.name.ends_with(".jpg"); });
    listing.add({file("a.jpg"), file("notes.txt")});
    REQUIRE(listing.entries().size() == 1);
    CHECK(listing.entries()[0].name == "a.jpg");
}

TEST_CASE("listing: a held name lets its entry past the filter until it is let go or removed") {
    nordend::fs::Listing listing;
    listing.set_only([](const Entry& entry) { return entry.name.ends_with(".jpg"); });
    listing.set_filter(false, ".notes");  // a hidden entry under the cursor, kept on its own
    listing.hold("New File");
    listing.add({file("a.jpg"), file("New File"), file(".notes")});
    CHECK(listing.entries().size() == 3);
    listing.hold({});
    CHECK(listing.entries().size() == 2);  // the hidden one stays kept

    listing.hold("New File");
    CHECK(listing.entries().size() == 3);
    listing.replace({"New File"}, {file("draft.txt")});  // renamed to a name the filter refuses
    CHECK(listing.held().empty());
    REQUIRE(listing.entries().size() == 2);
    listing.add({file("New File")});  // another one later: filtered as any other
    CHECK(listing.entries().size() == 2);
    listing.hold("New File");
    listing.clear();
    CHECK(listing.held().empty());
}

TEST_CASE("pick: the filter decides the files listed; folders always show") {
    Fixture f;
    Browser::Pick options;
    options.accept_label = "_Open";
    options.filters = {kImages, kText};
    f.pick(options);
    CHECK(f.browser.pick_bar().accept_label() == "Open");
    REQUIRE(f.browser.pick_bar().items().size() == 1);
    CHECK(f.browser.pick_bar().items()[0].text == "Images");
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos", "a.jpg", "B.JPG"});
    CHECK(nordend::views::status_of(*f.shown()) == "3 items, 3 filtered out");

    f.browser.set_pick_filter(1);
    CHECK(f.browser.pick_bar().items()[0].text == "Text");
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos", "main.cpp", "notes.txt"});

    // Enter on a file chooses it, with the filter in use.
    f.cursor_on("notes.txt");
    f.press(XKB_KEY_Return);
    REQUIRE(f.chosen.size() == 1);
    CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "notes.txt"});
    CHECK(f.filters[0] == std::optional<std::size_t>{1});

    // Two selected without --multiple: a word in the status bar, nothing chosen.
    f.press(XKB_KEY_Up, {.shift = true});
    f.press(XKB_KEY_Return);
    CHECK(f.chosen.size() == 1);
    CHECK(f.browser.status_bar().message() == "Choose one file");

    // Ctrl+Enter on a folder goes into it, as Enter does.
    f.cursor_on("photos");
    f.press(XKB_KEY_Return, {.ctrl = true});
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    CHECK(f.chosen.size() == 1);
    CHECK(f.shown()->path() == f.root / "photos");

    f.press(XKB_KEY_Escape);
    CHECK(f.cancelled == 1);
}

TEST_CASE("pick: a file made in the chooser shows past the filter while it is named") {
    Fixture f;
    Browser::Pick options;
    options.filters = {kImages};
    f.pick(options);
    const auto new_file = [&f] {
        f.press(XKB_KEY_k, {.ctrl = true});
        REQUIRE(f.browser.command_palette().is_open());
        f.browser.command_palette().set_query("New Empty File");
        REQUIRE(f.browser.command_palette().highlighted());
        f.press(XKB_KEY_Return);
        REQUIRE(run_until(f.loop, [&f] {
            const Entry* const entry = f.shown()->cursor_entry();
            return entry != nullptr && entry->name == "New File";
        }));
        REQUIRE(f.browser.name_editor().active());
        CHECK(f.browser.name_editor().field().text() == "New File");
    };

    // Named as an image: it stays, under the cursor.
    new_file();
    f.type("draft.jpg");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] {
        const Entry* const entry = f.shown()->cursor_entry();
        return entry != nullptr && entry->name == "draft.jpg";
    }));
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos", "a.jpg", "B.JPG", "draft.jpg"});

    // Left unnamed: the filter has it again once the field closes.
    new_file();
    f.press(XKB_KEY_Escape);
    CHECK_FALSE(f.browser.name_editor().active());
    REQUIRE(f.shown()->cursor_entry() != nullptr);  // on the nearest entry still listed
    CHECK(f.shown()->cursor_entry()->name == "draft.jpg");
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos", "a.jpg", "B.JPG", "draft.jpg"});
    CHECK(stdfs::exists(f.root / "New File"));
}

TEST_CASE("pick: several files with --multiple; no filter, every file and no filter line") {
    Fixture f;
    Browser::Pick options;
    options.multiple = true;
    f.pick(options);
    CHECK(f.browser.pick_bar().items().empty());
    CHECK(names(*f.shown()).size() == 6);
    f.cursor_on("a.jpg");
    f.press(XKB_KEY_Down, {.shift = true});  // a.jpg, B.JPG
    f.browser.accept_pick();
    REQUIRE(f.chosen.size() == 1);
    CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "a.jpg", f.root / "B.JPG"});
    CHECK_FALSE(f.filters[0].has_value());
}

TEST_CASE("pick: a selection is chosen even when the cursor's file went away") {
    Fixture f;
    Browser::Pick options;
    options.multiple = true;
    f.pick(options);
    f.cursor_on("a.jpg");
    f.press(XKB_KEY_Down, {.shift = true});
    f.press(XKB_KEY_Down, {.shift = true});  // a.jpg, B.JPG, data-0001
    REQUIRE(f.shown()->selected_count() == 3);
    const std::string under_cursor = f.shown()->cursor_entry()->name;
    stdfs::remove(f.root / under_cursor);  // an application tidying the folder meanwhile
    REQUIRE(run_until(f.loop, [&f] { return f.shown()->entries().size() == 5; }));
    REQUIRE(f.shown()->cursor_entry() == nullptr);  // the cursor lost its file, the rest stays
    REQUIRE(f.shown()->selected_count() == 2);

    f.browser.accept_pick();
    REQUIRE(f.chosen.size() == 1);
    CHECK(f.chosen[0].size() == 2);
    f.press(XKB_KEY_Return);  // Enter does the same
    REQUIRE(f.chosen.size() == 2);
    CHECK(f.chosen[1] == f.chosen[0]);
}

TEST_CASE("pick: only folders selected without --folders says so") {
    Fixture f;
    stdfs::create_directory(f.root / "zeta");
    Browser::Pick options;
    options.multiple = true;
    f.pick(options);
    f.cursor_on("photos");
    f.press(XKB_KEY_Down, {.shift = true});  // photos, zeta
    REQUIRE(f.shown()->selected_count() == 2);
    stdfs::remove(f.root / f.shown()->cursor_entry()->name);  // the cursor loses its entry
    REQUIRE(run_until(f.loop, [&f] { return f.shown()->cursor_entry() == nullptr; }));
    REQUIRE(f.shown()->selected_count() == 1);
    f.browser.accept_pick();
    CHECK(f.chosen.empty());
    CHECK(f.browser.status_bar().message() == "Folders cannot be chosen here, only files");
}

TEST_CASE("pick: folders, the one under the cursor or else the one shown") {
    Fixture f;
    Browser::Pick options;
    options.folders = true;
    options.filters = {kImages};
    f.pick(options);
    CHECK(f.browser.pick_bar().accept_label() == "Select");
    CHECK(f.browser.pick_bar().items().empty());  // filters are for files
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos"});

    f.cursor_on("photos");
    f.press(XKB_KEY_Return, {.ctrl = true});
    REQUIRE(f.chosen.size() == 1);
    CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "photos"});

    // Enter opens it as always; inside, nothing under the cursor: the folder shown.
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    REQUIRE(f.shown()->path() == f.root / "photos");
    CHECK(f.shown()->cursor_entry() == nullptr);
    f.browser.accept_pick();
    REQUIRE(f.chosen.size() == 2);
    CHECK(f.chosen[1] == std::vector<stdfs::path>{f.root / "photos"});
}

TEST_CASE("pick bar: the application's word without its mnemonic") {
    CHECK(nordend::views::without_mnemonic("_Open") == "Open");
    CHECK(nordend::views::without_mnemonic("Save __as") == "Save _as");
    CHECK(nordend::views::without_mnemonic("") == "");
}

TEST_CASE("pick: saving, the name typed into the folder shown, asked before replacing") {
    Fixture f;
    Browser::Pick options;
    options.save = true;
    options.name = "holiday.jpg";
    f.pick(options);
    CHECK(f.browser.pick_bar().accept_label() == "Save");
    CHECK(f.browser.pick_bar().saving());
    CHECK(f.browser.pick_bar().name_focused());
    CHECK(f.browser.pick_bar().name() == "holiday.jpg");

    // The stem is selected: typing replaces it, the extension stays.
    f.type("sea");
    CHECK(f.browser.pick_bar().name() == "sea.jpg");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return f.chosen.size() == 1; }));  // fstab asked first
    CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "sea.jpg"});

    // A name already there: a card first; Escape there keeps the chooser open.
    f.press(XKB_KEY_a, {.ctrl = true});
    f.type("a.jpg");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return f.browser.confirm_dialog().is_open(); }));
    CHECK(f.chosen.size() == 1);
    CHECK(f.browser.confirm_dialog().title() == "Replace \u201ca.jpg\u201d?");
    f.press(XKB_KEY_Escape);
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    CHECK(f.cancelled == 0);
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return f.browser.confirm_dialog().is_open(); }));
    f.press(XKB_KEY_Return);  // Replace
    REQUIRE(run_until(f.loop, [&f] { return f.chosen.size() == 2; }));
    CHECK(f.chosen[1] == std::vector<stdfs::path>{f.root / "a.jpg"});

    // A folder's name: into it.
    f.press(XKB_KEY_a, {.ctrl = true});
    f.type("photos");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    CHECK(f.shown()->path() == f.root / "photos");
    CHECK(f.chosen.size() == 2);

    // Names that cannot be.
    f.press(XKB_KEY_a, {.ctrl = true});
    f.press(XKB_KEY_BackSpace);
    f.press(XKB_KEY_Return);
    CHECK(f.browser.status_bar().message() == "Type a name for the file");
    f.type("a/b");
    f.press(XKB_KEY_Return);
    CHECK(f.chosen.size() == 2);
}

TEST_CASE(
    "pick: saving, Tab between the name and the view; a file the cursor goes to lends its name") {
    Fixture f;
    Browser::Pick options;
    options.save = true;
    options.name = "new.txt";
    f.pick(options);
    f.press(XKB_KEY_Tab);
    CHECK_FALSE(f.browser.pick_bar().name_focused());
    // Opening the folder did not take the name away; a move inside it does.
    f.browser.follow_pick_cursor();
    CHECK(f.browser.pick_bar().name() == "new.txt");
    f.cursor_on("notes.txt");
    f.browser.follow_pick_cursor();
    CHECK(f.browser.pick_bar().name() == "notes.txt");
    f.press(XKB_KEY_Tab);
    CHECK(f.browser.pick_bar().name_focused());
}

TEST_CASE("pick: an application's choices, listed and checked, come back with the choice") {
    Fixture f;
    Browser::Pick options;
    options.choices = {{.id = "encoding",
                        .label = "Encoding",
                        .options = {{"utf8", "UTF-8"}, {"latin1", "Latin-1"}},
                        .selected = "latin1"},
                       {.id = "ro", .label = "Read-only", .options = {}, .selected = "maybe"}};
    f.pick(options);
    const std::vector<nordend::views::PickBar::Item>& items = f.browser.pick_bar().items();
    REQUIRE(items.size() == 2);
    CHECK(items[0].text == "Encoding: Latin-1");
    CHECK(items[1].checkbox);
    CHECK_FALSE(items[1].checked);  // an unknown default: unchecked
    f.browser.set_pick_choice(1, "true");
    CHECK(f.browser.pick_bar().items()[1].checked);
    f.browser.set_pick_choice(0, "utf8");
    CHECK(f.browser.pick_bar().items()[0].text == "Encoding: UTF-8");
    f.cursor_on("notes.txt");
    f.press(XKB_KEY_Return);
    REQUIRE(f.choices.size() == 1);
    CHECK(f.choices[0] ==
          std::vector<std::pair<std::string, std::string>>{{"encoding", "utf8"}, {"ro", "true"}});
}

TEST_CASE("pick: saving keeps a .tar.gz whole when the name is typed over") {
    Fixture f;
    Browser::Pick options;
    options.save = true;
    options.name = "backup.tar.gz";
    f.pick(options);
    f.type("old");
    CHECK(f.browser.pick_bar().name() == "old.tar.gz");
}

TEST_CASE("pick: saving several files, into the folder chosen, asked once for those there") {
    Fixture f;
    Browser::Pick options;
    options.files = {"a.jpg", "new.txt", "notes.txt"};
    f.pick(options);
    CHECK(f.browser.pick_bar().accept_label() == "Save");
    CHECK_FALSE(f.browser.pick_bar().saving());  // no name field: the names are given
    CHECK(names(*f.shown()) == std::vector<std::string>{"photos"});
    f.browser.accept_pick();  // nothing under the cursor: the folder shown
    // fstab is asked about the folder on a worker first.
    REQUIRE(run_until(f.loop, [&f] { return f.browser.confirm_dialog().is_open(); }));
    CHECK(f.browser.confirm_dialog().title() == "Replace 2 files?");
    f.press(XKB_KEY_Return);
    REQUIRE(f.chosen.size() == 1);
    CHECK(f.chosen[0] ==
          std::vector<stdfs::path>{f.root / "a.jpg", f.root / "new.txt", f.root / "notes.txt"});
    // Into a folder without any of them: no question.
    f.cursor_on("photos");
    f.browser.accept_pick();
    REQUIRE(run_until(f.loop, [&f] { return f.chosen.size() == 2; }));
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    CHECK(f.chosen[1].front() == f.root / "photos" / "a.jpg");
}

TEST_CASE(
    "pick: saving, the name's field selects with the pointer: a drag, Shift+click, double click") {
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
    Browser::Pick options;
    options.save = true;
    options.name = "holiday.jpg";
    f.pick(options);
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    draw();
    REQUIRE(f.browser.pick_bar().name() == "holiday.jpg");
    const nordend::ui::Rect box = name_field(f.browser.pick_bar(), width, height);
    REQUIRE(box.width > 0.0F);
    const float left = box.x;
    const float right = box.right();
    const float y = box.y + (box.height / 2.0F);
    using Kind = nordend::ui::PointerEvent::Kind;
    const auto pointer = [&](Kind kind, float x, float at_y, int clicks = 1, bool shift = false) {
        f.browser.pointer({.kind = kind,
                           .x = x,
                           .y = at_y,
                           .button = nordend::ui::PointerButton::left,
                           .click_count = clicks,
                           .modifiers = {.shift = shift}},
                          Browser::Clock::now());
    };

    // A drag from the start of the name past the bar's edge: all of it.
    pointer(Kind::press, left + 1.0F, y);
    pointer(Kind::motion, width - 1.0F, 5.0F);
    pointer(Kind::release, width - 1.0F, 5.0F);
    f.type("x");
    CHECK(f.browser.pick_bar().name() == "x");
    f.press(XKB_KEY_z, {.ctrl = true});
    REQUIRE(f.browser.pick_bar().name() == "holiday.jpg");

    // A click at the start, Shift+click at the end.
    pointer(Kind::press, left + 1.0F, y);
    pointer(Kind::release, left + 1.0F, y);
    pointer(Kind::press, right - 1.0F, y, 1, true);
    pointer(Kind::release, right - 1.0F, y);
    f.type("y");
    CHECK(f.browser.pick_bar().name() == "y");
    f.press(XKB_KEY_z, {.ctrl = true});
    REQUIRE(f.browser.pick_bar().name() == "holiday.jpg");

    // A double click: all of it.
    pointer(Kind::press, (left + right) / 2.0F, y);
    pointer(Kind::release, (left + right) / 2.0F, y);
    pointer(Kind::press, (left + right) / 2.0F, y, 2);
    pointer(Kind::release, (left + right) / 2.0F, y);
    f.type("z");
    CHECK(f.browser.pick_bar().name() == "z");
}

TEST_CASE("pick: saving, a drag in the name ends when an overlay takes the button's release") {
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
    // F1 opens the shortcuts over the bar, Ctrl+K the palette.
    for (const bool palette : {false, true}) {
        CAPTURE(palette);
        Fixture f;
        Browser::Pick options;
        options.save = true;
        options.name = "holiday.jpg";
        f.pick(options);
        const auto draw = [&] {
            renderer.begin_frame(width, height, 1.0F, {});
            f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                           Browser::Clock::now());
            renderer.end_frame();
        };
        draw();
        const nordend::ui::Rect box = name_field(f.browser.pick_bar(), width, height);
        REQUIRE(box.width > 0.0F);
        const float y = box.y + (box.height / 2.0F);
        using Kind = nordend::ui::PointerEvent::Kind;
        const auto pointer = [&](Kind kind, float x) {
            f.browser.pointer({.kind = kind,
                               .x = x,
                               .y = y,
                               .button = nordend::ui::PointerButton::left,
                               .click_count = 1,
                               .modifiers = {}},
                              Browser::Clock::now());
        };

        pointer(Kind::press, box.right() - 1.0F);  // the caret at the end, a drag starts
        if (palette) {
            f.press(XKB_KEY_k, {.ctrl = true});
        } else {
            f.press(XKB_KEY_F1);
        }
        draw();
        pointer(Kind::release, box.right() - 1.0F);  // the overlay's
        f.press(XKB_KEY_Escape);
        draw();

        // The button is up: moving selects nothing, a click places the caret.
        pointer(Kind::motion, box.x + 1.0F);
        f.type("q");
        CHECK(f.browser.pick_bar().name() == "holiday.jpgq");
        f.press(XKB_KEY_z, {.ctrl = true});
        REQUIRE(f.browser.pick_bar().name() == "holiday.jpg");
        pointer(Kind::press, box.x + 1.0F);
        pointer(Kind::release, box.x + 1.0F);
        f.type("q");
        CHECK(f.browser.pick_bar().name() == "qholiday.jpg");
    }
}

TEST_CASE("pick: selecting by name works when opening, not while saving") {
    Fixture f;
    Browser::Pick options;
    options.multiple = true;
    f.pick(options);
    f.press(XKB_KEY_s, {.ctrl = true});
    REQUIRE(f.browser.command_palette().is_open());
    f.type("*.jpg");
    f.press(XKB_KEY_Return);
    CHECK(f.shown()->selected_names() == std::vector<std::string>{"a.jpg", "B.JPG"});

    Fixture g;
    Browser::Pick saving;
    saving.save = true;
    saving.name = "new.txt";
    g.pick(saving);
    g.press(XKB_KEY_Tab);  // the keyboard to the view
    g.press(XKB_KEY_s, {.ctrl = true});
    CHECK_FALSE(g.browser.command_palette().is_open());
    CHECK(g.browser.status_bar().message() == "Nothing is selected by name while saving");
    CHECK(g.browser.pick_bar().name() == "new.txt");
    const std::vector<nordend::views::PaletteItem> items = g.browser.palette_items();
    CHECK(std::ranges::none_of(items, [](const nordend::views::PaletteItem& item) {
        return item.id == "command:select_pattern";
    }));
}

TEST_CASE("file filter: primary_extension, matched_extension_length and known_extension_length") {
    using nordend::fs::glob_extension;
    using nordend::fs::known_extension_length;
    using nordend::fs::matched_extension_length;
    using nordend::fs::primary_extension;

    CHECK(glob_extension("*.png") == ".png");
    CHECK(glob_extension("*.tar.gz") == ".tar.gz");
    CHECK(glob_extension("*.[pP][nN][gG]") == ".png");
    CHECK(glob_extension("*").empty());
    CHECK(glob_extension("*.*").empty());
    CHECK(glob_extension("*.jp?").empty());
    CHECK(glob_extension("*.a..b").empty());

    const FileFilter png{.label = "PNG", .globs = {"*.png"}, .types = {}};
    const FileFilter jpeg{.label = "JPEG", .globs = {}, .types = {"image/jpeg"}};
    const FileFilter all{.label = "All", .globs = {"*"}, .types = {}};
    const FileFilter any_image{.label = "Images", .globs = {}, .types = {"image/*"}};

    CHECK(primary_extension(png, mime().get()) == ".png");
    const std::string jpeg_ext = primary_extension(jpeg, mime().get());
    CHECK((jpeg_ext == ".jpeg" || jpeg_ext == ".jpg"));
    CHECK(primary_extension(all, mime().get()).empty());
    CHECK(primary_extension(any_image, mime().get()).empty());

    CHECK(matched_extension_length(png, "shot.PNG", mime().get()) == 4);
    CHECK(matched_extension_length(png, ".png", mime().get()) == 0);
    CHECK(matched_extension_length(jpeg, "photo.jpg", mime().get()) == 4);
    CHECK(matched_extension_length(all, "photo.jpg", mime().get()) == 0);

    CHECK(known_extension_length("backup.tar.gz", mime().get()) == 7);
    CHECK(known_extension_length("photo.png", mime().get()) == 4);
    CHECK(known_extension_length("report.2026", mime().get()) == 0);
    CHECK(known_extension_length(".bashrc", mime().get()) == 0);
}

TEST_CASE("pick: saving updates extension with filter, switches filter on type and appends bare") {
    Fixture f;
    const FileFilter png{.label = "PNG", .globs = {"*.png"}, .types = {}};
    const FileFilter txt{.label = "Text", .globs = {"*.txt"}, .types = {}};
    const FileFilter all{.label = "All files", .globs = {"*"}, .types = {}};
    Browser::Pick options;
    options.save = true;
    options.name = "export.png";
    options.filters = {png, txt, all};
    options.filter = 0;
    f.pick(options);

    // Changing the filter swaps the extension while keeping the stem.
    f.browser.set_pick_filter(1);
    CHECK(f.browser.pick_bar().name() == "export.txt");
    CHECK(f.browser.pick_filter() == 1);

    // Switching to catch-all leaves the extension alone.
    f.browser.set_pick_filter(2);
    CHECK(f.browser.pick_bar().name() == "export.txt");

    // Switching back to PNG replaces the known .txt extension.
    f.browser.set_pick_filter(0);
    CHECK(f.browser.pick_bar().name() == "export.png");

    // Typing an explicit extension switches the active filter to match.
    f.press(XKB_KEY_a, {.ctrl = true});
    f.type("draft.txt");
    CHECK(f.browser.pick_filter() == 1);

    // Saving a bare name appends the active filter's primary extension.
    f.browser.set_pick_filter(0);
    f.press(XKB_KEY_a, {.ctrl = true});
    f.type("untitled");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return f.chosen.size() == 1; }));
    CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "untitled.png"});
    CHECK(f.filters[0] == 0);
}

TEST_CASE("pick: saving refuses a folder after appending an extension or before confirmation") {
    Fixture f;
    stdfs::create_directory(f.root / "eksport.png");
    const FileFilter png{.label = "PNG", .globs = {"*.png"}, .types = {}};
    Browser::Pick options;
    options.save = true;
    options.name = "eksport";
    options.filters = {png};
    options.filter = 0;
    f.pick(options);

    // Appending .png lands on the existing folder "eksport.png": refuse, never ask to replace.
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.status_bar().message().empty(); }));
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    CHECK(f.chosen.empty());

    // Target starts as a file, opens the Replace card, then turns into a folder before confirm.
    std::ofstream{f.root / "race.png"} << "old";
    f.press(XKB_KEY_a, {.ctrl = true});
    f.type("race");
    f.press(XKB_KEY_Return);
    REQUIRE(run_until(f.loop, [&f] { return f.browser.confirm_dialog().is_open(); }));
    stdfs::remove(f.root / "race.png");
    stdfs::create_directory(f.root / "race.png");
    f.press(XKB_KEY_Return);
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    REQUIRE(run_until(f.loop, [&f] {
        return f.browser.status_bar().message().find("race.png") != std::string::npos;
    }));
    CHECK(f.chosen.empty());
}

TEST_CASE("pick: refuses trash and returns real paths from search results") {
    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    };

    const RestoreTrash restore{nordend::fs::trash_sources()};
    const TempDir trash_root;
    const stdfs::path trash_dir = trash_root.path / "Trash";
    stdfs::create_directories(trash_dir / "files" / "old");
    stdfs::create_directories(trash_dir / "info");
    std::ofstream{trash_dir / "info" / "old.trashinfo"}
        << "[Trash Info]\nPath=/tmp/old\nDeletionDate=2026-12-01T10:00:00\n";
    nordend::fs::set_trash_sources(
        {.home = trash_dir, .tops = std::vector<stdfs::path>{}, .uid = ::geteuid()});

    // Folder chooser in the trash refuses with a message and never yields trash:///.
    {
        Fixture f;
        Browser::Pick options;
        options.folders = true;
        f.pick(options);
        f.browser.open(nordend::fs::trash_path());
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        f.browser.accept_pick();
        CHECK(f.chosen.empty());
        CHECK(f.browser.status_bar().message() == "Restore it first to open it");

        f.cursor_on("old");
        f.browser.accept_pick();
        CHECK(f.chosen.empty());
        CHECK(f.browser.status_bar().message() == "Restore it first to open it");
    }

    // Saving several files in the trash refuses with a message.
    {
        Fixture f;
        Browser::Pick options;
        options.files = {"a.txt", "b.txt"};
        f.pick(options);
        f.browser.open(nordend::fs::trash_path());
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        f.cursor_on("old");
        f.browser.accept_pick();
        CHECK(f.chosen.empty());
        CHECK(f.browser.status_bar().message() == "Nothing can be saved in the trash");
    }

    // Search results hand real absolute paths (path_of) to the application.
    {
        Fixture f;
        stdfs::create_directories(f.root / "sub" / "deep");
        std::ofstream{f.root / "sub" / "deep" / "x.txt"} << "d";

        Browser::Pick folders;
        folders.folders = true;
        f.pick(folders);
        f.browser.open(nordend::fs::search_path(f.root, "sub"));
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        // No folder under cursor in search results: refused, never search:///.
        f.browser.accept_pick();
        CHECK(f.chosen.empty());
        // Cursor on matched folder: real absolute path.
        f.press(XKB_KEY_Home);
        f.browser.accept_pick();
        REQUIRE(f.chosen.size() == 1);
        CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "sub"});
    }

    {
        Fixture f;
        stdfs::create_directories(f.root / "sub" / "deep");
        std::ofstream{f.root / "sub" / "deep" / "x.txt"} << "d";

        Browser::Pick files;
        f.pick(files);
        f.browser.open(nordend::fs::search_path(f.root, "x.txt"));
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        f.press(XKB_KEY_Home);
        f.browser.accept_pick();
        REQUIRE(f.chosen.size() == 1);
        CHECK(f.chosen[0] == std::vector<stdfs::path>{f.root / "sub" / "deep" / "x.txt"});
    }
}

TEST_CASE("browser: closing while background jobs are in flight does not crash") {
    const TempDir dir;
    std::ofstream{dir.path / "a.txt"} << "hello";
    // Destruction order matches app/main.cpp: Browser, DirectoryWatcher, WorkerPool, EventLoop.
    for (int mode = 0; mode < 3; ++mode) {
        EventLoop loop;
        WorkerPool pool{loop, 2};
        DirectoryWatcher watcher{loop};
        Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
        if (mode == 0) {
            Browser::Pick options;
            options.save = true;
            options.name = "new.txt";
            browser.set_pick(options, [](const Browser::Picked&) {}, [] {});
        }
        browser.open(dir.path);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        if (mode == 0) {
            browser.accept_pick();
        } else if (mode == 1) {
            browser.new_folder();
        } else {
            browser.new_empty_file();
        }
        // Destroy immediately before the worker finishes and before loop drains posted callbacks.
    }
}

TEST_CASE("pick: late save results are ignored when name, folder or cancel changes") {
    // Changing the typed name while the save probe is in flight drops the stale result.
    {
        Fixture f;
        Browser::Pick options;
        options.save = true;
        options.name = "first.txt";
        f.pick(options);
        f.browser.accept_pick();
        f.press(XKB_KEY_a, {.ctrl = true});
        f.type("second.txt");
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        CHECK(f.chosen.empty());
    }

    // Navigating to another folder while the save probe is in flight drops the stale result.
    {
        Fixture f;
        Browser::Pick options;
        options.save = true;
        options.name = "first.txt";
        f.pick(options);
        f.browser.accept_pick();
        f.browser.open(f.root / "photos");
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        CHECK(f.chosen.empty());
        CHECK(f.shown()->path() == f.root / "photos");
    }

    // Pressing Escape (Cancel) while the save probe is in flight cancels immediately and ignores
    // the late probe result.
    {
        Fixture f;
        Browser::Pick options;
        options.save = true;
        options.name = "first.txt";
        f.pick(options);
        f.browser.accept_pick();
        f.press(XKB_KEY_Escape);
        CHECK(f.cancelled == 1);
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        CHECK(f.chosen.empty());
    }

    // Multi-file save drops a stale result if the folder changes while waiting.
    {
        Fixture f;
        Browser::Pick options;
        options.files = {"new1.txt", "new2.txt"};
        f.pick(options);
        f.browser.accept_pick();
        f.browser.open(f.root / "photos");
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
        CHECK(f.chosen.empty());
    }
}
