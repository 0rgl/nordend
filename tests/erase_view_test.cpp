#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/thumbs/md5.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/shortcuts.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::TransferKind;
using nordend::fs::TrashSources;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace scope = nordend::views::scope;

namespace {

using Names = std::vector<std::string>;

Names listing(const fs::path& directory) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

void make(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file} << text;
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

nordend::ui::KeyEvent key(xkb_keysym_t keysym, nordend::ui::Modifiers modifiers = {}) {
    nordend::ui::KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

// A home with photos and a trash, and a "disk" with its own; the trash folder reads these while
// the fixture lives.
struct Fixture {
    TempDir dir;
    fs::path home = dir.path / "home";
    fs::path photos = home / "photos";
    fs::path disk = dir.path / "disk";
    TrashSources before = nordend::fs::trash_sources();
    TrashSources sources{
        .home = home / ".local/share/Trash", .tops = std::vector<fs::path>{disk}, .uid = geteuid()};
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    fs::path thumbnails = dir.path / "thumbnails";
    std::unique_ptr<Browser> browser;

    // with_thumbnails: the browser keeps its thumbnails in the fixture's own cache.
    explicit Fixture(bool with_thumbnails = false) {
        for (const char* name : {"P1.ORF", "P1.ORF.xmp", "P2.ORF", "a.txt"}) {
            make(photos / name, name);
        }
        fs::create_directories(disk / "shots");
        nordend::fs::set_trash_sources(sources);
        browser = std::make_unique<Browser>(
            loop, pool, watcher, nordend::fs::MimeDatabase::load(), [] {},
            [](nordend::ui::CursorShape /*shape*/) {},
            with_thumbnails ? std::make_shared<nordend::thumbs::Cache>(thumbnails, "nordend-test")
                            : nullptr);
        browser->set_home_trash(sources.home);
        browser->set_places(
            {{.label = "Home", .path = home, .icon = "home"},
             {.label = "Trash", .path = nordend::fs::trash_path(), .icon = "trash"}});
    }

    ~Fixture() {
        browser.reset();
        nordend::fs::set_trash_sources(before);
    }

    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    Fixture(Fixture&&) = delete;
    Fixture& operator=(Fixture&&) = delete;

    bool settle() {
        return run_until(loop, [&] { return !browser->loading(); });
    }

    bool press(const nordend::ui::KeyEvent& event) const {
        return browser->key(event, Browser::Clock::now());
    }

    // directory in the details, the cursor on cursor_on.
    std::shared_ptr<Folder> show(const fs::path& directory, const std::string& cursor_on) {
        browser->confirm_dialog().close();
        browser->context_menu().close();
        browser->open(directory);
        browser->set_mode(Browser::Mode::details);
        REQUIRE(settle());
        std::shared_ptr<Folder> folder = browser->details().folder();
        if (!cursor_on.empty()) {
            folder->select_name(cursor_on);
            REQUIRE(run_until(loop, [&] { return folder->cursor_entry() != nullptr; }));
        }
        return folder;
    }
};

}  // namespace

TEST_CASE("erase: Shift+Delete asks; Escape keeps everything, Enter deletes with the sidecar") {
    Fixture f;
    const std::shared_ptr<Folder> folder = f.show(f.photos, "P1.ORF");
    nordend::views::ConfirmDialog& card = f.browser->confirm_dialog();

    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    REQUIRE(card.is_open());
    CHECK(card.title() == "Delete “P1.ORF” permanently?");
    CHECK(card.detail() == "Adding up the size…");
    REQUIRE(f.settle());
    CHECK(card.detail().starts_with("With its darktable sidecar · "));
    CHECK(f.press(key(XKB_KEY_space)));  // the card takes every key; nothing else happens
    CHECK_FALSE(f.browser->quick_look().is_open());
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF", "a.txt"});

    // Enter at once, before the size is known: it goes once it is.
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    CHECK(f.press(key(XKB_KEY_Return)));
    CHECK_FALSE(card.is_open());
    REQUIRE(f.settle());
    CHECK(listing(f.photos) == Names{"P2.ORF", "a.txt"});
    CHECK(f.browser->status_bar().message().starts_with("Deleted “P1.ORF” permanently"));
    CHECK(listing(f.sources.home / "files").empty());  // nothing went to the trash
    REQUIRE(run_until(f.loop, [&] { return folder->entries().size() == 2; }));
    const nordend::fs::Entry* const cursor = folder->cursor_entry();
    CHECK((cursor != nullptr && cursor->name == "P2.ORF"));
}

TEST_CASE("erase: every key listed for the card works on it") {
    Fixture f;
    for (const nordend::views::Shortcut& shortcut : nordend::views::shortcuts()) {
        if ((shortcut.scope & scope::kConfirm) == 0) {
            continue;
        }
        for (const xkb_keysym_t keysym : shortcut.keysyms) {
            if (keysym == XKB_KEY_NoSymbol) {
                continue;
            }
            make(f.photos / "a.txt", "a");
            f.show(f.photos, "a.txt");
            CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
            REQUIRE(f.browser->confirm_dialog().is_open());
            CHECK(f.press(key(keysym, shortcut.modifiers)));
            CHECK_FALSE(f.browser->confirm_dialog().is_open());
            REQUIRE(f.settle());
            CHECK(fs::exists(f.photos / "a.txt") == (keysym == XKB_KEY_Escape));
        }
    }
}

TEST_CASE("erase: in the trash folder, Delete and Empty Trash delete for good") {
    Fixture f;
    make(f.disk / "shots" / "P9.ORF", "raw");
    const auto trash = [&](const fs::path& directory, const Names& names, const fs::path& top) {
        const nordend::fs::TransferResult result =
            nordend::fs::run_trash({.kind = TransferKind::trash,
                                    .source = directory,
                                    .names = names,
                                    .destination = f.sources.home,
                                    .force_copy = false,
                                    .trash_top = top},
                                   CancelToken{}, {});
        REQUIRE(result.errors.empty());
    };
    trash(f.photos, {"P1.ORF", "P2.ORF", "a.txt"}, {});
    trash(f.disk / "shots", {"P9.ORF"}, f.disk);
    const fs::path disk_trash = f.disk / std::format(".Trash-{}", geteuid());

    // Delete on a photo: it goes with its sidecar, the rest stays.
    const std::shared_ptr<Folder> folder = f.show(nordend::fs::trash_path(), "P1.ORF");
    REQUIRE(folder->entries().size() == 5);
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.browser->confirm_dialog().is_open());
    REQUIRE(f.settle());
    CHECK(f.browser->confirm_dialog().detail().starts_with("With its darktable sidecar"));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    CHECK(listing(f.sources.home / "files") == Names{"P2.ORF", "a.txt"});
    CHECK(listing(f.sources.home / "info") == Names{"P2.ORF.trashinfo", "a.txt.trashinfo"});
    REQUIRE(run_until(f.loop, [&] { return folder->entries().size() == 3; }));

    // Empty Trash from the menu on empty space: both trashes, after the card.
    folder->set_cursor(std::nullopt);
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.browser->context_menu().is_open());
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.browser->confirm_dialog().is_open());
    CHECK(f.browser->confirm_dialog().title() == "Empty the trash?");
    REQUIRE(f.settle());
    CHECK(f.browser->confirm_dialog().detail().starts_with("3 items · "));
    // Trashed after the question was asked: not what was answered.
    make(f.sources.home / "files" / "late.txt", "late");
    make(f.sources.home / "info" / "late.txt.trashinfo", "[Trash Info]\nPath=/late.txt\n");
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    CHECK(listing(f.sources.home / "files") == Names{"late.txt"});
    CHECK(listing(f.sources.home / "info") == Names{"late.txt.trashinfo"});
    fs::remove(f.sources.home / "files" / "late.txt");
    fs::remove(f.sources.home / "info" / "late.txt.trashinfo");
    CHECK(f.browser->status_bar().message().starts_with("Emptied the trash: 3 items deleted"));
    for (const fs::path& trash_dir : {f.sources.home, disk_trash}) {
        CHECK(listing(trash_dir / "files").empty());
        CHECK(listing(trash_dir / "info").empty());
    }
    CHECK(run_until(f.loop, [&] { return folder->entries().empty(); }));
    CHECK(run_until(f.loop, [&] { return f.browser->sidebar().places().at(1).icon == "trash"; }));

    // Nothing left: the card does not stay.
    f.browser->empty_trash();
    REQUIRE(f.settle());
    CHECK_FALSE(f.browser->confirm_dialog().is_open());
    CHECK(f.browser->status_bar().message() == "The trash is empty already");
}

TEST_CASE("erase view: what is trashed, deleted or renamed takes its thumbnails along") {
    Fixture f{true};
    make(f.photos / "Trip" / "P5.ORF", "raw");
    const auto thumbnail = [&](const fs::path& file) {
        const fs::path png = f.thumbnails / "large" /
                             (nordend::thumbs::md5_hex(nordend::thumbs::file_uri(file)) + ".png");
        if (!fs::exists(png)) {
            fs::create_directories(png.parent_path());
            const std::vector<std::uint8_t> data =
                nordend::picture::encode_png({.width = 1, .height = 1, .rgba = {0, 0, 0, 255}},
                                             {{"Thumb::URI", nordend::thumbs::file_uri(file)}});
            std::ofstream{png, std::ios::binary}.write(
                reinterpret_cast<const char*>(data.data()),  // NOLINT: bytes to char for write
                static_cast<std::streamsize>(data.size()));
        }
        return png;
    };
    const fs::path a = thumbnail(f.photos / "a.txt");
    const fs::path inside = thumbnail(f.photos / "Trip" / "P5.ORF");
    const fs::path renamed = thumbnail(f.photos / "P1.ORF");
    const fs::path stays = thumbnail(f.photos / "P2.ORF");

    // Delete: to the trash.
    f.show(f.photos, "a.txt");
    CHECK(f.press(key(XKB_KEY_Delete)));
    REQUIRE(f.settle());
    CHECK(run_until(f.loop, [&] { return !fs::exists(a); }));

    // F2: the old name's thumbnail goes.
    f.show(f.photos, "P1.ORF");
    CHECK(f.press(key(XKB_KEY_F2)));
    CHECK(f.press(key(XKB_KEY_a, {.ctrl = true})));
    nordend::ui::KeyEvent typed = key(XKB_KEY_NoSymbol);
    typed.text = "P7.ORF";
    CHECK(f.press(typed));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(run_until(f.loop, [&] { return fs::exists(f.photos / "P7.ORF"); }));
    CHECK(run_until(f.loop, [&] { return !fs::exists(renamed); }));

    // Shift+Delete on a folder: what it held goes too.
    f.show(f.photos, "Trip");
    CHECK(f.press(key(XKB_KEY_Delete, {.shift = true})));
    REQUIRE(f.browser->confirm_dialog().is_open());
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    REQUIRE_FALSE(fs::exists(f.photos / "Trip"));
    CHECK(run_until(f.loop, [&] { return !f.browser->forgetting_thumbnails(); }));
    CHECK_FALSE(fs::exists(inside));
    CHECK(fs::exists(stays));

    // Empty Trash: the thumbnails of what was in it.
    const fs::path trashed = thumbnail(f.sources.home / "files" / "a.txt");
    const std::shared_ptr<Folder> trash = f.show(nordend::fs::trash_path(), "");
    trash->set_cursor(std::nullopt);
    CHECK(f.press(key(XKB_KEY_Menu)));
    REQUIRE(f.browser->context_menu().is_open());
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.browser->confirm_dialog().is_open());
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.settle());
    CHECK(run_until(f.loop, [&] { return !f.browser->forgetting_thumbnails(); }));
    CHECK_FALSE(fs::exists(trashed));
    CHECK(fs::exists(stays));
}

TEST_CASE("erase view: batch rename swap drops reused-name thumbnails and moves the rest") {
    Fixture f{true};
    make(f.photos / "b.txt", "b");
    const auto thumbnail = [&](const fs::path& file) {
        const fs::path png = f.thumbnails / "large" /
                             (nordend::thumbs::md5_hex(nordend::thumbs::file_uri(file)) + ".png");
        fs::create_directories(png.parent_path());
        const std::vector<std::uint8_t> data =
            nordend::picture::encode_png({.width = 1, .height = 1, .rgba = {0, 0, 0, 255}},
                                         {{"Thumb::URI", nordend::thumbs::file_uri(file)}});
        std::ofstream{png, std::ios::binary}.write(
            reinterpret_cast<const char*>(data.data()),  // NOLINT: bytes to char for write
            static_cast<std::streamsize>(data.size()));
        return png;
    };
    const fs::path a_thumb = thumbnail(f.photos / "a.txt");
    const fs::path b_thumb = thumbnail(f.photos / "b.txt");
    const fs::path p2_thumb = thumbnail(f.photos / "P2.ORF");
    const fs::path p1_thumb = thumbnail(f.photos / "P1.ORF");

    f.show(f.photos, "a.txt");
    f.browser->rename_entries({{.from = "a.txt", .to = "b.txt"},
                               {.from = "b.txt", .to = "a.txt"},
                               {.from = "P2.ORF", .to = "P3.ORF"}});
    REQUIRE(f.settle());
    REQUIRE(fs::exists(f.photos / "P3.ORF"));
    REQUIRE(run_until(f.loop, [&] { return !f.browser->forgetting_thumbnails(); }));
    CHECK_FALSE(fs::exists(a_thumb));
    CHECK_FALSE(fs::exists(b_thumb));
    CHECK_FALSE(fs::exists(p2_thumb));
    CHECK(fs::exists(p1_thumb));
}
