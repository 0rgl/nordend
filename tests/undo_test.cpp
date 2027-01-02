#include "nordend/views/undo.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/fs/undo_batch.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/conflict_dialog.hpp"
#include "rename_probe.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::FileOperation;
using nordend::views::Folder;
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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}, std::string text = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.text = std::move(text);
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

const Modifiers kCtrl{.ctrl = true};
const Modifiers kCtrlShift{.ctrl = true, .shift = true};

// root/{photos/{P1.ORF, P1.ORF.xmp, P2.ORF}, album/}, a trash of its own.
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    fs::path photos = root / "photos";
    fs::path album = root / "album";
    fs::path trash = dir.path / "Trash";
    EventLoop loop;
    nordend::core::WorkerPool pool;
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    explicit Fixture(unsigned workers = 2) : pool{loop, workers} {
        fs::create_directories(photos);
        fs::create_directories(album);
        for (const char* name : {"P1.ORF", "P1.ORF.xmp", "P2.ORF"}) {
            std::ofstream{photos / name} << name;
        }
        browser.set_home_trash(trash);
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    // Presses event and waits for what it started.
    void run(const KeyEvent& event) {
        CHECK(press(event));
        REQUIRE(settle());
    }

    std::shared_ptr<Folder> show(const fs::path& folder, const std::string& cursor_on) {
        browser.open(folder);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
        std::shared_ptr<Folder> shown = browser.details().folder();
        if (!cursor_on.empty()) {
            shown->select_name(cursor_on);
            REQUIRE(run_until(loop, [&] { return shown->cursor_entry() != nullptr; }));
        }
        return shown;
    }

    [[nodiscard]] std::string message() { return browser.status_bar().message(); }
};

}  // namespace

TEST_CASE("undo: a rename, sidecars along; redo; then nothing left to undo") {
    Fixture f;
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_NoSymbol, {}, "Lake")));
    f.run(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.name_editor().active(); }));
    CHECK(listing(f.photos) == Names{"Lake.ORF", "Lake.ORF.xmp", "P2.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Undone: “Lake.ORF” is “P1.ORF” again");
    // The cursor follows the file back.
    const std::shared_ptr<Folder> shown = f.browser.details().folder();
    CHECK(run_until(f.loop, [&] {
        return shown->cursor_entry() != nullptr && shown->cursor_entry()->name == "P1.ORF";
    }));
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() == "Nothing to undo");

    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.photos) == Names{"Lake.ORF", "Lake.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Redone: “P1.ORF” is “Lake.ORF” again");
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(f.message() == "Nothing to redo");
    f.run(key(XKB_KEY_z, kCtrl));  // the redo is undone like any rename
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

TEST_CASE("undo: a change of case, the cursor along") {
    Fixture f;
    const std::shared_ptr<Folder> shown = f.show(f.photos, "P1.ORF");
    const auto cursor_on = [&](const std::string& name) {
        return run_until(f.loop, [&] {
            return shown->cursor_entry() != nullptr && shown->cursor_entry()->name == name;
        });
    };
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_a, kCtrl)));
    CHECK(f.press(key(XKB_KEY_NoSymbol, {}, "P1.orf")));
    f.run(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.name_editor().active(); }));
    CHECK(listing(f.photos) == Names{"P1.orf", "P1.orf.xmp", "P2.ORF"});
    CHECK(cursor_on("P1.orf"));

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(cursor_on("P1.ORF"));
}

TEST_CASE("undo: a batch rename goes back in one step, sidecars along; redo") {
    Fixture f;
    f.show(f.photos, "");
    f.browser.rename_entries(
        {{.from = "P1.ORF", .to = "Lake 1.ORF"}, {.from = "P2.ORF", .to = "Lake 2.ORF"}});
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"Lake 1.ORF", "Lake 1.ORF.xmp", "Lake 2.ORF"});
    CHECK(f.message() == "Renamed 2 items; 1 darktable sidecar followed");

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Undone: 2 items renamed");
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.photos) == Names{"Lake 1.ORF", "Lake 1.ORF.xmp", "Lake 2.ORF"});
    CHECK(f.message() == "Redone: 2 items renamed");

    // A name taken meanwhile: the undo changes nothing and says why.
    std::ofstream{f.photos / "P2.ORF"} << "new";
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"Lake 1.ORF", "Lake 1.ORF.xmp", "Lake 2.ORF", "P2.ORF"});
    CHECK(f.message() == "P2.ORF already exists");
}

TEST_CASE("undo: a move goes back, and comes again on redo") {
    Fixture f;
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album).empty());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Undone: “P1.ORF” back in photos");

    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(f.message() == "Redone: “P1.ORF” back in album");
}

TEST_CASE("undo: a move under another name gives the first one back, sidecars too") {
    Fixture f;
    std::ofstream{f.album / "P1.ORF"} << "album's P1";
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"P1 2.ORF", "P1 2.ORF.xmp", "P1.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album) == Names{"P1.ORF"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.album) == Names{"P1 2.ORF", "P1 2.ORF.xmp", "P1.ORF"});
}

TEST_CASE("undo: copies go to the trash, never deleted; redo brings them back") {
    Fixture f;
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album).empty());
    CHECK(listing(f.trash / "files") == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});  // the originals stay
    CHECK(f.message() == "Undone: “P1.ORF” moved to the trash");

    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(listing(f.trash / "files").empty());
    CHECK(f.message() == "Redone: “P1.ORF” restored");
}

TEST_CASE("undo: new links go to the trash, what they lead to stays; redo brings them back") {
    Fixture f;
    std::ofstream{f.album / "kept.txt"} << "kept";
    const std::shared_ptr<Folder> shown = f.show(f.root, "album");
    f.browser.create_links();
    REQUIRE(f.settle());
    REQUIRE(listing(f.root) == Names{"Link to album", "album", "photos"});
    CHECK(fs::read_symlink(f.root / "Link to album") == f.album);
    CHECK(f.message() == "Made 1 link");
    REQUIRE(run_until(f.loop, [&] { return shown->selected_names() == Names{"Link to album"}; }));

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.root) == Names{"album", "photos"});
    CHECK(listing(f.trash / "files") == Names{"Link to album"});
    CHECK(fs::is_symlink(f.trash / "files" / "Link to album"));
    CHECK(listing(f.album) == Names{"kept.txt"});  // what the link led to stays
    CHECK(f.message() == "Undone: “Link to album” moved to the trash");

    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.root) == Names{"Link to album", "album", "photos"});
    CHECK(fs::read_symlink(f.root / "Link to album") == f.album);
    CHECK(f.message() == "Redone: “Link to album” restored");

    // Several at once, one operation.
    const std::shared_ptr<Folder> photos = f.show(f.photos, "");
    for (const char* name : {"P1.ORF", "P2.ORF"}) {
        const auto& entries = photos->entries();
        const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        photos->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                           nordend::views::SelectMode::toggle);
    }
    REQUIRE(photos->selected_names() == Names{"P1.ORF", "P2.ORF"});
    f.browser.create_links();
    REQUIRE(f.settle());
    CHECK(listing(f.photos) ==
          Names{"Link to P1.ORF", "Link to P2.ORF", "P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Made 2 links");
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

TEST_CASE("undo: after a merge only what the copy made goes; what was there stays") {
    Fixture f;
    // album/photos is there already, with a file of its own and an older P2.ORF.
    fs::create_directories(f.album / "photos");
    std::ofstream{f.album / "photos" / "mine.txt"} << "mine";
    std::ofstream{f.album / "photos" / "P2.ORF"} << "album's P2";
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    f.show(f.root, "photos");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));  // merge the folders
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open() || !f.browser.loading(); }));
    if (dialog.is_open()) {
        CHECK(dialog.conflict().name == "P2.ORF");
        CHECK(f.press(key(XKB_KEY_r)));  // replace the older P2.ORF
    }
    REQUIRE(f.settle());
    REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF", "mine.txt"});

    f.run(key(XKB_KEY_z, kCtrl));
    // The new files go to the trash; the folder and what it held before stay.
    CHECK(listing(f.album / "photos") == Names{"P2.ORF", "mine.txt"});
    CHECK(fs::file_size(f.album / "photos" / "P2.ORF") == std::string{"album's P2"}.size());
    CHECK(listing(f.trash / "files") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

TEST_CASE("undo: a move merged into a folder goes back into its own, made again") {
    Fixture f;
    fs::create_directories(f.album / "photos");
    std::ofstream{f.album / "photos" / "mine.txt"} << "mine";
    std::ofstream{f.album / "photos" / "P2.ORF"} << "album's P2";
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    f.show(f.root, "photos");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));  // merge
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(dialog.conflict().name == "P2.ORF");
    CHECK(f.press(key(XKB_KEY_s)));  // keep album's P2.ORF: photos/P2.ORF stays behind
    REQUIRE(f.settle());
    REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF", "mine.txt"});
    REQUIRE(listing(f.photos) == Names{"P2.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.album / "photos") == Names{"P2.ORF", "mine.txt"});
    CHECK(f.message() == "Undone: “P1.ORF” back in photos");

    // All of it moved this time: the emptied photos folder is gone, and made again by the undo.
    fs::remove(f.album / "photos" / "P2.ORF");
    f.show(f.root, "photos");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    REQUIRE_FALSE(fs::exists(f.photos));
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.album / "photos") == Names{"mine.txt"});
}

TEST_CASE("undo: replaced files where there is no trash are said, never brought back") {
    Fixture f;
    f.browser.set_home_trash({});
    std::ofstream{f.album / "P2.ORF"} << "album's P2";
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"P2.ORF"});

    CHECK(f.press(key(XKB_KEY_z, kCtrl)));  // only a replaced file: nothing to bring back
    CHECK(f.message() == "1 replaced file cannot be brought back");
    CHECK(listing(f.album) == Names{"P2.ORF"});
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    CHECK(f.message() == "Nothing to undo");

    // Everything in photos: P1.ORF is new, P2.ORF replaces album's again.
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_a, kCtrl)));
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(dialog.conflict().name == "P2.ORF");
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    f.browser.set_home_trash(f.trash);  // for what the undo takes away
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album) == Names{"P2.ORF"});
    CHECK(f.message() ==
          "Undone: “P1.ORF” moved to the trash; 1 replaced file cannot be brought back");
}

TEST_CASE("undo: a paste that replaced files brings them back, and redo replaces them again") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    const auto holds = [](const fs::path& file) {
        std::string text;
        std::getline(std::ifstream{file}, text);
        return text;
    };
    std::ofstream{f.album / "P2.ORF"} << "album's P2";
    const auto paste_all = [&](const KeyEvent& take) {
        f.show(f.photos, "P1.ORF");
        CHECK(f.press(key(XKB_KEY_a, kCtrl)));
        CHECK(f.press(take));
        f.show(f.album, "");
        CHECK(f.press(key(XKB_KEY_v, kCtrl)));
        REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
        CHECK(dialog.conflict().kept);
        CHECK(f.press(key(XKB_KEY_r)));
        REQUIRE(f.settle());
    };
    const Names all{"P1.ORF", "P1.ORF.xmp", "P2.ORF"};

    SUBCASE("copied") {
        paste_all(key(XKB_KEY_c, kCtrl));
        CHECK(listing(f.album) == all);
        CHECK(holds(f.trash / "files/P2.ORF") == "album's P2");

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(f.message() == "Undone: “P1.ORF” moved to the trash; 1 replaced file is back");
        CHECK(listing(f.album) == Names{"P2.ORF"});
        CHECK(holds(f.album / "P2.ORF") == "album's P2");

        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(f.message() == "Redone: “P1.ORF” restored; 1 file replaced again");
        CHECK(listing(f.album) == all);
        CHECK(holds(f.album / "P2.ORF") == "P2.ORF");

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(holds(f.album / "P2.ORF") == "album's P2");
    }
    SUBCASE("moved") {
        paste_all(key(XKB_KEY_x, kCtrl));
        CHECK(listing(f.photos).empty());

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(f.message() == "Undone: 2 items back in photos; 1 replaced file is back");
        CHECK(listing(f.photos) == all);
        CHECK(holds(f.album / "P2.ORF") == "album's P2");
        CHECK(listing(f.trash / "files").empty());

        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(f.message() == "Redone: 2 items back in album; 1 file replaced again");
        CHECK(listing(f.album) == all);
        CHECK(holds(f.trash / "files/P2.ORF") == "album's P2");
    }
    SUBCASE("the trash emptied before the undo") {
        paste_all(key(XKB_KEY_c, kCtrl));
        fs::remove_all(f.trash);
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(f.message() ==
              "Undone: “P1.ORF” moved to the trash; 1 replaced file cannot be brought back");
        CHECK(holds(f.album / "P2.ORF") == "P2.ORF");
    }
}

TEST_CASE("undo: one paste that replaced a name twice is undone from the newest") {
    for (const bool there : {true, false}) {
        for (const bool move : {false, true}) {
            CAPTURE(there);
            CAPTURE(move);
            Fixture f;
            nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
            const auto holds = [](const fs::path& file) {
                std::string text;
                std::getline(std::ifstream{file}, text);
                return text;
            };
            // Through a link, a folder is a request of its own, as one on another disk is.
            fs::create_directories(f.root / "real");
            const fs::path other = f.root / "other";
            fs::create_directory_symlink(f.root / "real", other);
            std::ofstream{other / "P2.ORF"} << "other's P2";
            if (there) {
                std::ofstream{f.album / "P2.ORF"} << "album's P2";
            }
            const std::string files =
                std::format("{}\nfile://{}\nfile://{}", move ? "cut" : "copy",
                            (f.photos / "P2.ORF").string(), (other / "P2.ORF").string());
            f.browser.set_system_clipboard(
                {.offer = [](const auto& /*formats*/) {},
                 .clear = [] {},
                 .owned = [] { return false; },
                 .generation = [] { return std::uint64_t{1}; },
                 .types = [] { return Names{"x-special/gnome-copied-files"}; },
                 .read = [&](const std::string& /*type*/,
                             const auto& done) { f.loop.post([done, files] { done(files); }); }});
            f.show(f.album, "");
            CHECK(f.press(key(XKB_KEY_v, kCtrl)));
            const auto answer = [&] {
                while (
                    run_until(f.loop, [&] { return dialog.is_open() || !f.browser.loading(); }) &&
                    dialog.is_open()) {
                    CHECK(f.press(key(XKB_KEY_r)));
                }
            };
            answer();
            REQUIRE(f.settle());
            CHECK(holds(f.album / "P2.ORF") == "other's P2");

            f.browser.undo();
            REQUIRE(f.settle());
            CHECK_FALSE(dialog.is_open());
            CHECK(holds(f.album / "P2.ORF") == (there ? "album's P2" : ""));
            if (move) {
                CHECK(holds(f.photos / "P2.ORF") == "P2.ORF");
                CHECK(holds(other / "P2.ORF") == "other's P2");
            }

            f.browser.redo();
            REQUIRE(f.settle());
            CHECK_FALSE(dialog.is_open());
            CHECK(holds(f.album / "P2.ORF") == "other's P2");

            f.browser.undo();
            REQUIRE(f.settle());
            CHECK(holds(f.album / "P2.ORF") == (there ? "album's P2" : ""));
        }
    }
}

TEST_CASE("undo: a replaced file whose new one is gone comes back, with nothing to redo") {
    Fixture f;
    std::ofstream{f.album / "P2.ORF"} << "album's P2";
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    fs::remove(f.album / "P2.ORF");
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() == "Undone: 1 replaced file is back");
    CHECK(fs::file_size(f.album / "P2.ORF") == std::string{"album's P2"}.size());
    CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
    CHECK(f.message() == "Nothing to redo");
    CHECK(listing(f.album) == Names{"P2.ORF"});
}

TEST_CASE("undo: only replaced files, and the trash emptied: said once") {
    Fixture f;
    std::ofstream{f.album / "P2.ORF"} << "album's P2";
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    fs::remove_all(f.trash);
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() == "1 replaced file cannot be brought back");
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    CHECK(f.message() == "Nothing to undo");
}

TEST_CASE("undo: Delete is undone by restoring; a permanent delete cannot be") {
    Fixture f;
    f.show(f.photos, "P2.ORF");
    f.run(key(XKB_KEY_Delete));
    REQUIRE(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(f.message() == "Undone: “P2.ORF” restored");
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});

    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    f.run(key(XKB_KEY_Return));
    REQUIRE(listing(f.photos).empty());
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() == "A permanent delete cannot be undone");
}

TEST_CASE("undo: what is done while an undo or redo is on its way is what Ctrl+Z undoes next") {
    Fixture f{1};  // one worker: work is done in the order it was asked for
    f.show(f.photos, "P2.ORF");
    f.browser.rename_entries({{.from = "P1.ORF", .to = "Lake.ORF"}});
    REQUIRE(f.settle());

    // Done before the undo of Lake.ORF, which was asked for later.
    f.browser.rename_entries({{.from = "P2.ORF", .to = "Sea.ORF"}});
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "Sea.ORF"});
    CHECK_FALSE(f.browser.undone_operation().has_value());
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    // The same with a redo: Sea.ORF again, then Lake.ORF done before the redo is.
    f.browser.rename_entries({{.from = "P1.ORF", .to = "Lake.ORF"}});
    CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"Lake.ORF", "Lake.ORF.xmp", "Sea.ORF"});
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "Sea.ORF"});
}

TEST_CASE("undo: a permanent delete while an undo is on its way leaves nothing to undo") {
    Fixture f{1};
    f.show(f.photos, "");
    f.browser.rename_entries({{.from = "P1.ORF", .to = "Lake.ORF"}});
    REQUIRE(f.settle());
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    REQUIRE(run_until(f.loop, [&] { return f.browser.confirm_dialog().is_open(); }));
    f.browser.undo();
    CHECK(f.press(key(XKB_KEY_Return)));  // confirmed before the undo is done
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    REQUIRE(f.browser.last_operation().has_value());
    CHECK(f.browser.last_operation()->kind == FileOperation::Kind::erase);
    CHECK_FALSE(f.browser.undone_operation().has_value());
}

TEST_CASE("undo: a new folder goes to the trash while it is empty") {
    Fixture f;
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_n, kCtrlShift)));
    REQUIRE(run_until(f.loop, [&] { return f.browser.name_editor().active(); }));
    CHECK(f.press(key(XKB_KEY_Escape)));  // keeps "New Folder"
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"New Folder"});

    // Something put in it: not taken away.
    std::ofstream{f.album / "New Folder" / "note.txt"} << "mine";
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() == "“New Folder” has changed since it was made: not undone");
    CHECK(listing(f.album) == Names{"New Folder"});

    fs::remove(f.album / "New Folder" / "note.txt");
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album).empty());
    CHECK(listing(f.trash / "files") == Names{"New Folder"});
}

TEST_CASE("undo: what changed meanwhile is said, and undo goes on working") {
    Fixture f;
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    REQUIRE(listing(f.album) == Names{"P2.ORF"});
    fs::remove(f.album / "P2.ORF");  // another program took it away

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message().find("P2.ORF") != std::string::npos);
    CHECK(f.message().find("could not be") != std::string::npos);
    // Nothing came back: nothing to redo, and Ctrl+Z still answers.
    CHECK_FALSE(f.browser.undone_operation().has_value());
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() != "Still undoing the last one");
}

TEST_CASE("undo: what the messages say") {
    using Kind = FileOperation::Kind;
    CHECK(nordend::views::describe({.kind = Kind::trash,
                                    .items = {{.from = "/a/x.txt", .to = "/T/files/x.2.txt"},
                                              {.from = "/a/y.txt", .to = "/T/files/y.txt"}},
                                    .modes = {}}) == "2 items moved to the trash");
    CHECK(nordend::views::describe({.kind = Kind::move,
                                    .items = {{.from = "/a/x.txt", .to = "/b/x.txt"}},
                                    .modes = {}}) == "“x.txt” back in b");
    CHECK(nordend::views::describe(
              {.kind = Kind::restore, .items = {}, .modes = {}, .replaced = 1}) ==
          "1 item restored");
    CHECK(nordend::views::describe(
              {.kind = Kind::restore, .items = {}, .modes = {}, .replaced = 2}) ==
          "2 items restored");
    CHECK(nordend::views::describe({.kind = Kind::move, .items = {}, .modes = {}, .replaced = 1}) ==
          "1 item");
    CHECK(nordend::views::describe({.kind = Kind::restore,
                                    .items = {{.from = "/T/files/x.txt", .to = "/a/x.txt"}},
                                    .modes = {},
                                    .replaced = 1}) == "2 items restored");
}

TEST_CASE("undo: undoing with Replace says what came back; the newer file is in the trash") {
    Fixture f;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();

    // Restore from Trash replacing a newer file with the same name.
    f.show(f.photos, "P2.ORF");
    f.run(key(XKB_KEY_Delete));
    REQUIRE(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    std::ofstream{f.photos / "P2.ORF"} << "newer";

    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));  // Replace
    REQUIRE(f.settle());
    CHECK(f.message() == "Undone: 1 replaced file is back");
    CHECK(listing(f.trash / "files") == Names{"P2.ORF"});

    // Move back replacing a newer file with the same name.
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    REQUIRE(listing(f.album) == Names{"P2.ORF"});
    std::ofstream{f.photos / "P2.ORF"} << "newer again";

    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return dialog.is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));  // Replace
    REQUIRE(f.settle());
    CHECK(f.message() == "Undone: “P2.ORF” back in photos");
    CHECK(listing(f.trash / "files") == Names{"P2.2.ORF", "P2.ORF"});
}

TEST_CASE("undo: redo after an undo that only replaced files refuses cleanly and does not wedge") {
    Fixture f;
    f.show(f.photos, "P2.ORF");
    CHECK(f.press(key(XKB_KEY_x, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    REQUIRE(listing(f.album) == Names{"P2.ORF"});

    // Put a new file at the original place, then undo with Replace, where there is no trash.
    f.browser.set_home_trash({});
    std::ofstream{f.photos / "P2.ORF"} << "replacement";
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    REQUIRE(run_until(f.loop, [&f] { return f.browser.conflict_dialog().is_open(); }));
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    REQUIRE(f.browser.undone_operation().has_value());
    REQUIRE(f.browser.undone_operation()->items.empty());
    REQUIRE(f.browser.undone_operation()->replaced == 1);

    // Redo must say it cannot be brought back, clear redo_, and never leave undoing_ stuck.
    CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
    CHECK(f.message() == "1 replaced file cannot be brought back");
    CHECK_FALSE(f.browser.undone_operation().has_value());

    // Subsequent undo/redo must still work normally.
    f.show(f.photos, "P2.ORF");
    f.browser.rename_entries({{.from = "P2.ORF", .to = "Renamed.ORF"}});
    REQUIRE(f.settle());
    REQUIRE(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "Renamed.ORF"});
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(f.message() != "Still undoing the last one");
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

namespace {

std::string text_in(const fs::path& file) {
    std::string text;
    std::getline(std::ifstream{file}, text);
    return text;
}

void write(const fs::path& file, const std::string& text) { std::ofstream{file} << text; }

// Takes names in the photos (Ctrl+C or Ctrl+X) and pastes them into the album.
void paste(Fixture& f, const Names& names, bool cut) {
    const std::shared_ptr<Folder> photos = f.show(f.photos, names.front());
    photos->select_band(names, {});
    CHECK(f.press(key(cut ? XKB_KEY_x : XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
}

// Answers every question asked until nothing runs; how many there were.
int answer_all(Fixture& f, xkb_keysym_t with) {
    int asked = 0;
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    while (run_until(f.loop, [&] { return dialog.is_open() || !f.browser.loading(); }) &&
           dialog.is_open()) {
        ++asked;
        CHECK(f.press(key(with)));
    }
    return asked;
}

}  // namespace

TEST_CASE("undo: a sidecar that was there before the photo came stays, on redo as well") {
    for (const bool move : {false, true}) {
        CAPTURE(move);
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        write(f.album / "P1.ORF.xmp", "theirs");
        write(f.album / "P1_01.ORF.xmp", "theirs too");
        paste(f, {"P1.ORF", "P2.ORF"}, move);
        REQUIRE(f.settle());
        write(f.album / "P2.ORF.xmp", "written since");
        const Names before{"P1.ORF.xmp", "P1_01.ORF.xmp"};
        const Names after{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "P2.ORF", "P2.ORF.xmp"};
        REQUIRE(listing(f.album) == after);
        for (int round = 0; round < 2; ++round) {
            CAPTURE(round);
            f.run(key(XKB_KEY_z, kCtrl));
            CHECK(listing(f.album) == before);
            CHECK(text_in(f.album / "P1.ORF.xmp") == "theirs");
            if (move) {
                CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF", "P2.ORF.xmp"});
            } else {
                CHECK(listing(f.trash / "files") == Names{"P1.ORF", "P2.ORF", "P2.ORF.xmp"});
            }
            f.run(key(XKB_KEY_Z, kCtrlShift));
            CHECK(listing(f.album) == after);
        }
    }
}

TEST_CASE("undo: a sidecar trashed before is not brought along by a redo") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    fs::create_directories(f.trash / "files");
    fs::create_directories(f.trash / "info");
    write(f.trash / "files/P1.ORF.xmp", "long gone");
    write(f.trash / "info/P1.ORF.xmp.trashinfo",
          nordend::fs::trash_info(f.album / "P1.ORF.xmp", 1'600'000'000));
    paste(f, {"P1.ORF"}, false);
    REQUIRE(f.settle());
    f.run(key(XKB_KEY_z, kCtrl));
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.album) == Names{"P1.ORF"});
    CHECK(listing(f.trash / "files") == Names{"P1.ORF.xmp"});
}

TEST_CASE("undo: replaced files left by a question stopped or skipped go back with the next one") {
    for (const bool move : {false, true}) {
        for (const bool redo_first : {false, true}) {
            const xkb_keysym_t leave = move == redo_first ? XKB_KEY_Escape : XKB_KEY_s;
            CAPTURE(move);
            CAPTURE(redo_first);
            Fixture f;
            fs::remove(f.photos / "P1.ORF.xmp");
            write(f.album / "P1.ORF", "old P1.ORF");
            write(f.album / "P2.ORF", "old P2.ORF");
            paste(f, {"P1.ORF", "P2.ORF"}, move);
            CHECK(answer_all(f, XKB_KEY_r) == 2);
            // Files are copied side by side: the one that arrived first is undone last.
            REQUIRE(f.browser.last_operation().has_value());
            const std::string last =
                f.browser.last_operation()->kept.front().to.filename().string();
            const std::string first = last == "P1.ORF" ? "P2.ORF" : "P1.ORF";
            // An undo asks: of a copy because the file changed, of a move because its name is
            // taken.
            write((move ? f.photos : f.album) / last, "mine");

            CHECK(f.press(key(XKB_KEY_z, kCtrl)));
            CHECK(answer_all(f, leave) == 1);
            CHECK(text_in(f.album / first) == "old " + first);
            CHECK(text_in(f.album / last) == (move ? last : "mine"));
            CHECK(f.browser.last_operation().has_value());

            if (!redo_first) {  // the rest, then all of it again
                CHECK(f.press(key(XKB_KEY_z, kCtrl)));
                CHECK(answer_all(f, XKB_KEY_r) == 1);
                CHECK(text_in(f.album / last) == "old " + last);
                CHECK(text_in(f.album / first) == "old " + first);
                CHECK_FALSE(f.browser.last_operation().has_value());
                CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
                CHECK(answer_all(f, XKB_KEY_r) == 0);
                CHECK(text_in(f.album / last) == (move ? last : "mine"));
                CHECK(text_in(f.album / first) == first);
            } else {  // only what had gone back, then all of it in one undo
                CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
                CHECK(answer_all(f, XKB_KEY_r) == 0);
                CHECK(text_in(f.album / first) == first);
                CHECK_FALSE(f.browser.undone_operation().has_value());
                CHECK(f.press(key(XKB_KEY_z, kCtrl)));
                CHECK(answer_all(f, XKB_KEY_r) == 1);
                CHECK(text_in(f.album / last) == "old " + last);
                CHECK(text_in(f.album / first) == "old " + first);
            }
        }
    }
}

TEST_CASE("undo: items left by an undo or a redo are done by the next one, once each") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    SUBCASE("a move: a name taken, skipped") {
        paste(f, {"P1.ORF", "P2.ORF"}, true);
        REQUIRE(f.settle());
        write(f.photos / "P1.ORF", "in the way");
        CHECK(f.press(key(XKB_KEY_z, kCtrl)));
        CHECK(answer_all(f, XKB_KEY_s) == 1);
        CHECK(listing(f.album) == Names{"P1.ORF"});
        fs::remove(f.photos / "P1.ORF");
        write(f.album / "P2.ORF", "another");  // not the undo's any more
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album) == Names{"P2.ORF"});
        CHECK(text_in(f.album / "P2.ORF") == "another");
        CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
        fs::remove(f.album / "P2.ORF");
        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(listing(f.album) == Names{"P1.ORF", "P2.ORF"});
    }
    SUBCASE("a copy: a redo that finds a name taken") {
        paste(f, {"P1.ORF", "P2.ORF"}, false);
        REQUIRE(f.settle());
        f.run(key(XKB_KEY_z, kCtrl));
        write(f.album / "P1.ORF", "in the way");
        CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
        CHECK(answer_all(f, XKB_KEY_s) == 1);
        CHECK(listing(f.album) == Names{"P1.ORF", "P2.ORF"});
        fs::remove(f.album / "P1.ORF");
        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(text_in(f.album / "P1.ORF") == "P1.ORF");
        CHECK_FALSE(f.browser.undone_operation().has_value());
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
    }
    SUBCASE("a file gone for good is not looked for again") {
        paste(f, {"P1.ORF", "P2.ORF"}, true);
        REQUIRE(f.settle());
        fs::remove(f.album / "P1.ORF");
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.photos) == Names{"P2.ORF"});
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(f.message() == "Nothing to undo");
    }
}

TEST_CASE("undo: a sidecar its photo left behind follows with the next one") {
    for (const bool move : {false, true}) {
        CAPTURE(move);
        Fixture f;
        paste(f, {"P1.ORF"}, move);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with(".xmp") ? EIO : 0;
            };
            f.run(key(XKB_KEY_z, kCtrl));
        }
        CHECK(listing(f.album) == Names{"P1.ORF.xmp"});
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
        CHECK_FALSE(f.browser.last_operation().has_value());
        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    }
}

TEST_CASE("undo: the question says when nothing takes the place of a file changed since") {
    Fixture f;
    write(f.album / "P1.ORF", "old");
    paste(f, {"P1.ORF"}, false);
    CHECK(answer_all(f, XKB_KEY_r) == 1);
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    write(f.album / "P1.ORF", "mine");
    write(f.album / "P1.ORF.xmp", "mine too");
    nordend::views::ConflictDialog& dialog = f.browser.conflict_dialog();
    const auto asked = [&] { return dialog.is_open(); };

    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    REQUIRE(run_until(f.loop, asked));
    CHECK(std::string{dialog.note()} ==
          "Replace keeps the new one; the old one goes to the trash.");
    CHECK(f.press(key(XKB_KEY_a)));  // for the rest: not for what only goes
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(run_until(f.loop, asked));
    CHECK(dialog.conflict().name == "P1.ORF.xmp");
    CHECK(std::string{dialog.note()} == "Replace moves it to the trash; nothing takes its place.");
    CHECK(f.press(key(XKB_KEY_r)));
    REQUIRE(f.settle());
    CHECK(listing(f.album) == Names{"P1.ORF"});
    CHECK(text_in(f.album / "P1.ORF") == "old");
    CHECK(text_in(f.trash / "files/P1.ORF.xmp") == "mine too");
}

namespace {

// name in the photos and in other/ pasted into the album at once, as from two disks: the second
// replaces the first.
fs::path paste_two(Fixture& f, bool move, const std::string& name = "P2.ORF") {
    fs::create_directories(f.root / "real");
    const fs::path other = f.root / "other";
    fs::create_directory_symlink(f.root / "real", other);
    write(other / name, "other's");
    const std::string files = std::format("{}\nfile://{}\nfile://{}", move ? "cut" : "copy",
                                          (f.photos / name).string(), (other / name).string());
    f.browser.set_system_clipboard(
        {.offer = [](const auto& /*formats*/) {},
         .clear = [] {},
         .owned = [] { return false; },
         .generation = [] { return std::uint64_t{1}; },
         .types = [] { return Names{"x-special/gnome-copied-files"}; },
         .read = [&f, files](const std::string& /*type*/,
                             const auto& done) { f.loop.post([done, files] { done(files); }); }});
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    answer_all(f, XKB_KEY_r);
    REQUIRE(text_in(f.album / name) == "other's");
    return other;
}

}  // namespace

TEST_CASE("undo: of two files pasted under one name, the older waits for the newer") {
    for (const bool there : {false, true}) {
        for (const bool move : {false, true}) {
            for (const bool skip : {false, true}) {
                CAPTURE(there);
                CAPTURE(move);
                CAPTURE(skip);
                const xkb_keysym_t leave = skip ? XKB_KEY_s : XKB_KEY_Escape;
                Fixture f;
                if (there) {
                    write(f.album / "P2.ORF", "old");
                }
                const std::string old = there ? "old" : "";
                const fs::path other = paste_two(f, move);
                write(move ? other / "P2.ORF" : f.album / "P2.ORF", "mine");
                const std::string newest = move ? "other's" : "mine";

                CHECK(f.press(key(XKB_KEY_z, kCtrl)));
                CHECK(answer_all(f, leave) == 1);
                CHECK(text_in(f.album / "P2.ORF") == newest);
                CHECK(text_in(f.photos / "P2.ORF") == (move ? "" : "P2.ORF"));
                CHECK(f.press(key(XKB_KEY_z, kCtrl)));
                CHECK(answer_all(f, XKB_KEY_r) == 1);
                CHECK(text_in(f.album / "P2.ORF") == old);
                CHECK(text_in(f.photos / "P2.ORF") == "P2.ORF");
                CHECK_FALSE(f.browser.last_operation().has_value());

                write(f.album / "P2.ORF", "in the way");
                CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
                CHECK(answer_all(f, leave) == 1);
                CHECK(text_in(f.album / "P2.ORF") == "in the way");
                CHECK(text_in(f.photos / "P2.ORF") == "P2.ORF");
                CHECK(f.press(key(XKB_KEY_Z, kCtrlShift)));
                CHECK(answer_all(f, XKB_KEY_r) == 1);
                CHECK(text_in(f.album / "P2.ORF") == newest);
                CHECK_FALSE(f.browser.undone_operation().has_value());
            }
        }
    }
}

TEST_CASE("undo: Escape on a question stops all of it") {
    Fixture f;
    write(f.album / "P2.ORF", "old");
    paste(f, {"P1.ORF", "P2.ORF"}, false);
    CHECK(answer_all(f, XKB_KEY_r) == 1);
    write(f.album / "P2.ORF", "mine");
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    CHECK(answer_all(f, XKB_KEY_Escape) == 1);
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK_FALSE(f.browser.undone_operation().has_value());
    CHECK(f.press(key(XKB_KEY_z, kCtrl)));
    CHECK(answer_all(f, XKB_KEY_r) == 1);
    CHECK(listing(f.album) == Names{"P2.ORF"});
    CHECK(text_in(f.album / "P2.ORF") == "old");
}

TEST_CASE("undo: a file on a disk that is not mounted is not gone for good") {
    using nordend::fs::TransferKind;
    const TempDir dir;
    const fs::path disk = dir.path / "disk";  // its mount point stays when it is unmounted
    fs::create_directories(disk);
    fs::create_directories(dir.path / "photos");
    write(dir.path / "fstab", std::format("UUID=1 {} ext4 defaults 0 0\n", disk.string()));
    for (const bool mounts : {false, true}) {
        CAPTURE(mounts);
        nordend::fs::TransferRequest request{.source = disk,
                                             .names = {"a"},
                                             .destination = dir.path / "photos",
                                             .fstab = mounts ? dir.path / "fstab" : fs::path{},
                                             .trash = dir.path / "Trash",
                                             .undo = true};
        const std::vector<fs::path> gone =
            mounts ? std::vector<fs::path>{} : std::vector{disk / "a"};
        CHECK(nordend::fs::run_trash(request, {}, {}).settled == gone);
        request.kind = TransferKind::move;
        CHECK(nordend::fs::run_transfer(request, {}, {}).settled == gone);
        request.kept.push_back({.from = dir.path / "photos/a",
                                .to = disk / "a",
                                .trashed = {},
                                .was = {},
                                .there = {}});
        CHECK(nordend::fs::run_transfer(request, {}, {}).settled == gone);
        CHECK(nordend::fs::run_swap(request, {}, {}).settled == gone);
    }
}

TEST_CASE("undo: a sidecar comes back with its photo when another photo had the same name") {
    Fixture f;
    paste_two(f, false, "P1.ORF");
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album).empty());
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(text_in(f.album / "P1.ORF") == "other's");
}

TEST_CASE("undo: names to give back go with the folder that went back") {
    std::optional<FileOperation> undo{
        {.kind = FileOperation::Kind::move,
         .items = {{.from = "/a/D", .to = "/b/D"}, {.from = "/a/E", .to = "/b/E"}},
         .modes = {},
         .changed_names = {{.path = "/b/D/x_y", .name = "x:y"},
                           {.path = "/b/E/z_", .name = "z:"}}}};
    nordend::views::leave_unfinished(undo, {"/b/E"}, {});
    REQUIRE(undo.has_value());
    REQUIRE(undo->changed_names.size() == 1);
    CHECK(undo->changed_names.front().path == "/b/D/x_y");
}

TEST_CASE("undo: cancelling a transfer of it that waits stops those after it") {
    using namespace nordend::fs;
    const TempDir dir;
    for (const char* const folder : {"from", "to"}) {
        fs::create_directories(dir.path / folder);
    }
    for (const char* const file : {"from/a", "from/b", "from/c", "to/a"}) {
        write(dir.path / file, file);
    }
    EventLoop loop;
    TransferId waiting = 0;
    std::vector<TransferResult> results;
    TransferQueue queue{loop,
                        {},
                        [&](const Conflict&, const std::function<void(Resolution)>& answer) {
                            CHECK(queue.cancel(waiting));
                            answer(Resolution::replace);
                        },
                        [&](TransferId, const TransferRequest&, const TransferResult& result) {
                            results.push_back(result);
                        }};
    const auto batch = std::make_shared<UndoBatch>();
    const auto move = [&](const char* name) {
        return queue.submit({.kind = TransferKind::move,
                             .source = dir.path / "from",
                             .names = {name},
                             .destination = dir.path / "to",
                             .undo = true,
                             .batch = batch});
    };
    move("a");
    waiting = move("b");
    move("c");
    REQUIRE(run_until(loop, [&] { return results.size() == 3; }));
    CHECK(text_in(dir.path / "to/a") == "from/a");
    CHECK(listing(dir.path / "from") == Names{"b", "c"});
}

TEST_CASE("undo: a sidecar moved by itself does not follow a photo moved with it") {
    const std::vector<nordend::fs::TransferRequest> moves =
        nordend::views::move_back({.kind = FileOperation::Kind::move,
                                   .items = {{.from = "/a/P.ORF", .to = "/c/P.ORF"},
                                             {.from = "/b/P.ORF.xmp", .to = "/c/P.ORF.xmp"}},
                                   .modes = {}});
    REQUIRE(moves.size() == 2);
    CHECK(moves[0].names == Names{"P.ORF.xmp"});  // the last first
    CHECK(moves[1].names == Names{"P.ORF"});
    CHECK(moves[0].strangers.empty());
    CHECK(moves[1].strangers == std::vector<fs::path>{"/c/P.ORF.xmp"});
}

TEST_CASE("undo: New Folder with Selection moves selection with sidecars, undoes and redoes") {
    Fixture f;
    const std::shared_ptr<Folder> shown = f.show(f.photos, "");
    for (const char* name : {"P1.ORF", "P2.ORF"}) {
        const auto& entries = shown->entries();
        const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
        REQUIRE(it != entries.end());
        shown->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                          nordend::views::SelectMode::toggle);
    }
    REQUIRE(shown->selected_names() == Names{"P1.ORF", "P2.ORF"});

    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.browser.name_editor().field().text() == "New Folder");
    CHECK(listing(f.photos) == Names{"New Folder"});
    CHECK(listing(f.photos / "New Folder") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    REQUIRE(run_until(f.loop, [&] { return shown->selected_names() == Names{"New Folder"}; }));

    // Keep default name, then Ctrl+Z brings everything back and removes the empty folder.
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(f.browser.name_editor().active());
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.trash / "files").empty());  // rmdir, never trashed

    // Ctrl+Shift+Z recreates the folder and moves the files back into it; another Ctrl+Z undoes it.
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(listing(f.photos) == Names{"New Folder"});
    CHECK(listing(f.photos / "New Folder") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.trash / "files").empty());
}

TEST_CASE("undo: New Folder with Selection uses free name, merges first rename, later ones alone") {
    Fixture f;
    fs::create_directories(f.photos / "New Folder");
    const std::shared_ptr<Folder> shown = f.show(f.photos, "P1.ORF");

    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.browser.name_editor().field().text() == "New Folder 2");
    CHECK(listing(f.photos / "New Folder 2") == Names{"P1.ORF", "P1.ORF.xmp"});

    // First rename from the opened editor folds into the move operation.
    CHECK(f.press(key(XKB_KEY_NoSymbol, {}, "Trip")));
    f.run(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.name_editor().active(); }));
    CHECK(listing(f.photos) == Names{"New Folder", "P2.ORF", "Trip"});
    CHECK(listing(f.photos / "Trip") == Names{"P1.ORF", "P1.ORF.xmp"});

    // One Ctrl+Z undoes both the rename and the move, removing the empty "Trip".
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"New Folder", "P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.trash / "files").empty());

    // Redo recreates "Trip" and puts the files back in it.
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.photos) == Names{"New Folder", "P2.ORF", "Trip"});
    CHECK(listing(f.photos / "Trip") == Names{"P1.ORF", "P1.ORF.xmp"});

    // A later rename is a separate undoable operation.
    REQUIRE(run_until(f.loop, [&] {
        return std::ranges::any_of(shown->entries(),
                                   [](const auto& entry) { return entry.name == "Trip"; });
    }));
    shown->select_name("Trip");
    REQUIRE(shown->cursor_entry() != nullptr);
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_NoSymbol, {}, "Holiday")));
    f.run(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.name_editor().active(); }));
    CHECK(listing(f.photos) == Names{"Holiday", "New Folder", "P2.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"New Folder", "P2.ORF", "Trip"});
    CHECK(listing(f.photos / "Trip") == Names{"P1.ORF", "P1.ORF.xmp"});

    // Closing the opened editor with Escape, then renaming later with F2, also undoes alone.
    shown->select_name("P2.ORF");
    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_Escape)));
    REQUIRE(run_until(f.loop, [&] {
        return shown->cursor_entry() != nullptr && shown->cursor_entry()->name == "New Folder 2";
    }));
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_NoSymbol, {}, "Later")));
    f.run(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.name_editor().active(); }));
    CHECK(listing(f.photos / "Later") == Names{"P2.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos / "New Folder 2") == Names{"P2.ORF"});
}

TEST_CASE("undo: New Folder with Selection keeps the folder when another file is inside") {
    Fixture f;
    f.show(f.photos, "P1.ORF");
    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_Escape)));

    std::ofstream{f.photos / "New Folder" / "stranger.txt"} << "keep";
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) == Names{"New Folder", "P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.photos / "New Folder") == Names{"stranger.txt"});
    CHECK(listing(f.trash / "files").empty());
}

TEST_CASE("undo: New Folder with Selection removes the empty folder when nothing moved") {
    Fixture f;
    f.show(f.photos, "P2.ORF");
    fs::remove(f.photos / "P2.ORF");  // gone before the transfer starts
    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK_FALSE(f.browser.last_operation().has_value());
}

TEST_CASE("undo: New Folder with Selection keeps a selection made while the move waited") {
    for (const bool repick : {true, false}) {
        CAPTURE(repick);
        Fixture f;
        // Block the transfer queue on a conflict so the new-folder move waits behind it.
        std::ofstream{f.album / "blocker.txt"} << "old";
        std::ofstream{f.root / "blocker.txt"} << "new";
        f.show(f.root, "blocker.txt");
        CHECK(f.press(key(XKB_KEY_c, kCtrl)));
        f.show(f.album, "");
        CHECK(f.press(key(XKB_KEY_v, kCtrl)));
        REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));

        f.browser.open(f.photos);
        REQUIRE(run_until(f.loop, [&] {
            const std::shared_ptr<Folder> shown = f.browser.details().folder();
            return shown && shown->path() == f.photos && !shown->model().loading();
        }));
        const std::shared_ptr<Folder> shown = f.browser.details().folder();
        shown->select_name("P1.ORF");
        REQUIRE(shown->cursor_entry() != nullptr);

        f.browser.new_folder_with_selection();
        REQUIRE(run_until(f.loop, [&] { return f.browser.transfers_pending() == 2; }));

        if (repick) {
            shown->select_name("P2.ORF");
        }

        // Cancel the blocking copy so the queued move finishes with no overlay open.
        CHECK(f.press(key(XKB_KEY_Escape)));
        REQUIRE(f.settle());
        CHECK(listing(f.photos / "New Folder") == Names{"P1.ORF", "P1.ORF.xmp"});
        if (repick) {
            CHECK_FALSE(f.browser.name_editor().active());
            CHECK(shown->selected_names() == Names{"P2.ORF"});
        } else {
            CHECK(f.browser.name_editor().active());
            CHECK(f.browser.name_editor().field().text() == "New Folder");
            REQUIRE(
                run_until(f.loop, [&] { return shown->selected_names() == Names{"New Folder"}; }));
        }
    }
}

TEST_CASE("undo: failed redo of New Folder with Selection removes the empty folder") {
    Fixture f;
    f.show(f.photos, "P2.ORF");
    f.browser.new_folder_with_selection();
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_Escape)));

    f.run(key(XKB_KEY_z, kCtrl));
    REQUIRE(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    // Source disappears before redo: make_destination creates the folder, nothing moves,
    // and the empty folder is cleaned up with rmdir.
    fs::remove(f.photos / "P2.ORF");
    f.run(key(XKB_KEY_Z, kCtrlShift));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK_FALSE(f.browser.undone_operation().has_value());
}

TEST_CASE("undo: retry merges into the original copy or move so one Ctrl+Z undoes everything") {
    SUBCASE("copy loose files") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        fs::permissions(f.photos / "P2.ORF", fs::perms::none);
        paste(f, {"P1.ORF", "P2.ORF"}, false);
        REQUIRE(f.settle());
        fs::permissions(f.photos / "P2.ORF", fs::perms::owner_all);
        REQUIRE(listing(f.album) == Names{"P1.ORF"});

        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);
        f.browser.retry_operation(retry_id);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album) == Names{"P1.ORF", "P2.ORF"});

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
        CHECK(listing(f.trash / "files") == Names{"P1.ORF", "P2.ORF"});
        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(listing(f.album) == Names{"P1.ORF", "P2.ORF"});
    }
    SUBCASE("move loose files") {
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with("P2.ORF") ? EIO : 0;
            };
            paste(f, {"P1.ORF", "P2.ORF"}, true);
            REQUIRE(f.settle());
        }
        REQUIRE(listing(f.album) == Names{"P1.ORF"});
        REQUIRE(listing(f.photos) == Names{"P2.ORF"});

        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);
        f.browser.retry_operation(retry_id);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album) == Names{"P1.ORF", "P2.ORF"});
        REQUIRE(listing(f.photos).empty());

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
        CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
        f.run(key(XKB_KEY_Z, kCtrlShift));
        CHECK(listing(f.album) == Names{"P1.ORF", "P2.ORF"});
    }
    SUBCASE("copy inside a merged folder") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        fs::create_directories(f.album / "photos");
        write(f.album / "photos" / "keep.txt", "keep");
        fs::permissions(f.photos / "P2.ORF", fs::perms::none);

        f.show(f.root, "photos");
        CHECK(f.press(key(XKB_KEY_c, kCtrl)));
        f.show(f.album, "");
        CHECK(f.press(key(XKB_KEY_v, kCtrl)));
        REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
        CHECK(f.press(key(XKB_KEY_r)));  // Merge
        REQUIRE(f.settle());
        fs::permissions(f.photos / "P2.ORF", fs::perms::owner_all);
        REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "keep.txt"});

        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);
        f.browser.retry_operation(retry_id);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "P2.ORF", "keep.txt"});

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album / "photos") == Names{"keep.txt"});
        CHECK(listing(f.trash / "files") == Names{"P1.ORF", "P2.ORF"});
    }
    SUBCASE("move inside a merged folder") {
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        fs::create_directories(f.album / "photos");
        write(f.album / "photos" / "keep.txt", "keep");
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with("P2.ORF") ? EIO : 0;
            };
            f.show(f.root, "photos");
            CHECK(f.press(key(XKB_KEY_x, kCtrl)));
            f.show(f.album, "");
            CHECK(f.press(key(XKB_KEY_v, kCtrl)));
            REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));
            CHECK(f.press(key(XKB_KEY_r)));  // Merge
            REQUIRE(f.settle());
        }
        REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "keep.txt"});
        REQUIRE(listing(f.photos) == Names{"P2.ORF"});

        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);
        f.browser.retry_operation(retry_id);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "P2.ORF", "keep.txt"});
        CHECK_FALSE(fs::exists(f.photos));

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
        CHECK(listing(f.album / "photos") == Names{"keep.txt"});
    }
    SUBCASE("refused retry then successful retry still merges into original undo") {
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with("P2.ORF") ? EIO : 0;
            };
            paste(f, {"P1.ORF", "P2.ORF"}, true);
            REQUIRE(f.settle());
        }
        const std::uint64_t first_retry =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(first_retry != 0);

        const fs::path saved = f.dir.path / "album-saved";
        fs::rename(f.album, saved);
        f.browser.retry_operation(first_retry);
        REQUIRE(f.settle());
        const std::uint64_t second_retry =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(second_retry != 0);

        fs::rename(saved, f.album);
        f.browser.refresh_current_folder();
        REQUIRE(f.settle());
        f.browser.retry_operation(second_retry);
        REQUIRE(f.settle());
        REQUIRE(listing(f.album) == Names{"P1.ORF", "P2.ORF"});

        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
        CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
    }
}

TEST_CASE("undo: another operation before retry makes retry a separate undoable operation") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    write(f.photos / "other.txt", "other");
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& from, const std::string&, unsigned) {
            return from.ends_with("P2.ORF") ? EIO : 0;
        };
        paste(f, {"P1.ORF", "P2.ORF"}, true);
        REQUIRE(f.settle());
    }
    const std::uint64_t retry_id = f.browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);

    // Another operation replaces undo_ before the retry runs.
    f.show(f.photos, "");
    f.browser.rename_entries({{.from = "other.txt", .to = "renamed.txt"}});
    REQUIRE(f.settle());

    f.browser.retry_operation(retry_id);
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P2.ORF"});

    // Ctrl+Z undoes only the retried file, leaving P1.ORF in album.
    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album) == Names{"P1.ORF"});
    CHECK(listing(f.photos) == Names{"P2.ORF", "renamed.txt"});
}

TEST_CASE("undo: undoing the original operation clears its Retry button and palette command") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& from, const std::string&, unsigned) {
            return from.ends_with("P2.ORF") ? EIO : 0;
        };
        paste(f, {"P1.ORF", "P2.ORF"}, true);
        REQUIRE(f.settle());
    }
    const std::uint64_t retry_id = f.browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);
    const auto has_retry_cmd = [&] {
        const auto items = f.browser.palette_items();
        return std::ranges::any_of(
            items, [](const auto& item) { return item.id == "command:retry_failed"; });
    };
    CHECK(has_retry_cmd());

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album).empty());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
    CHECK_FALSE(has_retry_cmd());
    for (const auto& entry : f.browser.operations_panel().snapshot().recent) {
        CHECK(entry.retry_id == 0);
    }
    f.browser.retry_operation(retry_id);
    CHECK(f.browser.transfers_pending() == 0);
}

TEST_CASE("undo: retrying a failed file in a newly copied folder undoes only the retried file") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    fs::permissions(f.photos / "P2.ORF", fs::perms::none);

    f.show(f.root, "photos");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    f.run(key(XKB_KEY_v, kCtrl));
    fs::permissions(f.photos / "P2.ORF", fs::perms::owner_all);
    REQUIRE(listing(f.album / "photos") == Names{"P1.ORF"});

    const std::uint64_t retry_id = f.browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);
    f.browser.retry_operation(retry_id);
    REQUIRE(f.settle());
    REQUIRE(listing(f.album / "photos") == Names{"P1.ORF", "P2.ORF"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album / "photos") == Names{"P1.ORF"});
    CHECK(listing(f.trash / "files") == Names{"P2.ORF"});
}

TEST_CASE("undo: multi-folder retry stays one recent entry and undoes as one operation") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");

    // Put an earlier operation in Recent to confirm a 12-folder retry does not evict it.
    paste(f, {"P1.ORF"}, false);
    REQUIRE(f.settle());
    REQUIRE(f.browser.operations_panel().snapshot().recent.size() == 1);
    const std::string earlier_title = f.browser.operations_panel().snapshot().recent.at(0).title;

    const fs::path src_tree = f.root / "tree";
    const fs::path dst_tree = f.album / "tree";
    for (int i = 0; i < 12; ++i) {
        const std::string sub = std::format("d{:02}", i);
        fs::create_directories(src_tree / sub);
        fs::create_directories(dst_tree / sub);
        write(src_tree / sub / "ok.txt", std::format("ok{}", i));
        write(src_tree / sub / "bad.txt", std::format("bad{}", i));
        write(dst_tree / sub / "keep.txt", "keep");
    }

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& path, const std::string&, unsigned) {
            return path.ends_with("bad.txt") ? EIO : 0;
        };
        f.show(f.root, "tree");
        CHECK(f.press(key(XKB_KEY_x, kCtrl)));
        f.show(f.album, "");
        CHECK(f.press(key(XKB_KEY_v, kCtrl)));
        answer_all(f, XKB_KEY_r);
        REQUIRE(f.settle());
    }

    REQUIRE(f.browser.operations_panel().snapshot().recent.size() == 2);
    const auto original = f.browser.operations_panel().snapshot().recent.at(0);
    REQUIRE(original.retry_id != 0);
    CHECK(original.retry_count == 12);

    // First retry fails again: still one recent entry with all 12 items, earlier entry kept.
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& path, const std::string&, unsigned) {
            return path.ends_with("bad.txt") ? EIO : 0;
        };
        f.browser.retry_operation(original.retry_id);
        REQUIRE(f.settle());
    }
    const auto after_fail = f.browser.operations_panel().snapshot().recent;
    REQUIRE(after_fail.size() == 3);
    CHECK(after_fail.at(0).title == original.title);
    CHECK(after_fail.at(0).error);
    REQUIRE(after_fail.at(0).retry_id != 0);
    CHECK(after_fail.at(0).retry_count == 12);
    CHECK(after_fail.at(1).retry_id == 0);
    CHECK(after_fail.at(2).title == earlier_title);

    // Second retry succeeds: all 12 move, still one recent entry, and one Ctrl+Z undoes everything.
    f.browser.retry_operation(after_fail.at(0).retry_id);
    REQUIRE(f.settle());
    const auto after_ok = f.browser.operations_panel().snapshot().recent;
    REQUIRE(after_ok.size() == 4);
    CHECK(after_ok.at(0).title == original.title);
    CHECK(after_ok.at(0).status == "Done");
    CHECK(after_ok.at(0).retry_id == 0);
    CHECK(after_ok.at(3).title == earlier_title);
    CHECK_FALSE(fs::exists(src_tree));
    for (int i = 0; i < 12; ++i) {
        const std::string sub = std::format("d{:02}", i);
        CHECK(listing(dst_tree / sub) == Names{"bad.txt", "keep.txt", "ok.txt"});
    }

    f.run(key(XKB_KEY_z, kCtrl));
    for (int i = 0; i < 12; ++i) {
        const std::string sub = std::format("d{:02}", i);
        CHECK(listing(dst_tree / sub) == Names{"keep.txt"});
        CHECK(listing(src_tree / sub) == Names{"bad.txt", "ok.txt"});
    }
}

TEST_CASE("undo: refused undo keeps Retry, full undo clears it") {
    const auto has_retry_cmd = [](Fixture& f) {
        const auto items = f.browser.palette_items();
        return std::ranges::any_of(
            items, [](const auto& item) { return item.id == "command:retry_failed"; });
    };

    SUBCASE("refused undo keeps Retry until a full undo completes") {
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with("P2.ORF") ? EIO : 0;
            };
            paste(f, {"P1.ORF", "P2.ORF"}, true);
            REQUIRE(f.settle());
        }
        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);
        REQUIRE(has_retry_cmd(f));

        // Hide album so undo is refused.
        const fs::path saved = f.dir.path / "album-away";
        fs::rename(f.album, saved);
        f.run(key(XKB_KEY_z, kCtrl));
        fs::rename(saved, f.album);
        f.browser.refresh_current_folder();
        REQUIRE(f.settle());

        CHECK(f.browser.last_operation().has_value());
        CHECK(std::ranges::any_of(
            f.browser.operations_panel().snapshot().recent,
            [retry_id](const auto& entry) { return entry.retry_id == retry_id; }));
        CHECK(has_retry_cmd(f));

        // Full undo removes the Retry button.
        f.run(key(XKB_KEY_z, kCtrl));
        CHECK(listing(f.album).empty());
        CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
        for (const auto& entry : f.browser.operations_panel().snapshot().recent) {
            CHECK(entry.retry_id == 0);
        }
        CHECK_FALSE(has_retry_cmd(f));
    }

    SUBCASE("retrying while undoing keeps Retry; superseded full undo still clears Retry") {
        Fixture f;
        fs::remove(f.photos / "P1.ORF.xmp");
        write(f.photos / "other.txt", "other");
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& from, const std::string&, unsigned) {
                return from.ends_with("P2.ORF") ? EIO : 0;
            };
            paste(f, {"P1.ORF", "P2.ORF"}, true);
            REQUIRE(f.settle());
        }
        const std::uint64_t retry_id =
            f.browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);

        // Pause undo on a conflict in photos.
        write(f.photos / "P1.ORF", "new");
        f.show(f.photos, "");
        CHECK(f.press(key(XKB_KEY_z, kCtrl)));
        REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));

        // Retrying the batch being undone says so and leaves the button.
        f.browser.retry_operation(retry_id);
        CHECK(f.message() == "Still undoing the last one");
        CHECK(f.browser.operations_panel().snapshot().recent.at(0).retry_id == retry_id);

        // Another user operation supersedes undo_ while undo is still paused.
        f.browser.rename_entries({{.from = "other.txt", .to = "renamed.txt"}});
        REQUIRE(run_until(f.loop, [&] { return fs::exists(f.photos / "renamed.txt"); }));

        // Completing the superseded undo still clears the original Retry button.
        CHECK(f.press(key(XKB_KEY_r)));
        REQUIRE(f.settle());
        CHECK(listing(f.album).empty());
        CHECK_FALSE(has_retry_cmd(f));
        for (const auto& entry : f.browser.operations_panel().snapshot().recent) {
            CHECK(entry.retry_id == 0);
        }
    }
}

TEST_CASE("undo: Ctrl+Z while a retry is in progress undoes nothing") {
    Fixture f;
    fs::remove(f.photos / "P1.ORF.xmp");
    write(f.root / "blocker.txt", "new");
    write(f.album / "blocker.txt", "old");
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& from, const std::string&, unsigned) {
            return from.ends_with("P2.ORF") ? EIO : 0;
        };
        paste(f, {"P1.ORF", "P2.ORF"}, true);
        REQUIRE(f.settle());
    }
    const std::uint64_t retry_id = f.browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);

    // Block the queue so the retry waits behind it.
    f.show(f.root, "blocker.txt");
    CHECK(f.press(key(XKB_KEY_c, kCtrl)));
    f.show(f.album, "");
    CHECK(f.press(key(XKB_KEY_v, kCtrl)));
    REQUIRE(run_until(f.loop, [&] { return f.browser.conflict_dialog().is_open(); }));

    // While retry is preparing on the pool, undo does nothing.
    f.browser.retry_operation(retry_id);
    f.browser.undo();
    CHECK(f.message() == "Wait for the retry to finish");
    CHECK(listing(f.album) == Names{"P1.ORF", "blocker.txt"});
    CHECK(f.browser.last_operation().has_value());

    // Once retry is queued behind the blocker, undo still does nothing.
    REQUIRE(run_until(f.loop, [&] {
        const auto& queued = f.browser.operations_panel().snapshot().queued;
        return queued.size() == 1 && (queued.at(0).id & (std::uint64_t{1} << 62U)) == 0;
    }));
    f.browser.undo();
    CHECK(f.message() == "Wait for the retry to finish");
    CHECK(f.browser.transfers_pending() == 2);
    CHECK(listing(f.album) == Names{"P1.ORF", "blocker.txt"});

    // Cancel the blocker: retry finishes and one Ctrl+Z undoes both files.
    f.browser.cancel_transfer();
    REQUIRE(f.settle());
    REQUIRE(listing(f.album) == Names{"P1.ORF", "P2.ORF", "blocker.txt"});

    f.run(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.album) == Names{"blocker.txt"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P2.ORF"});
}
