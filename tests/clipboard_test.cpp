#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::ClipboardFiles;
using nordend::views::MenuItem;
using nordend::views::SystemClipboard;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace views = nordend::views;

namespace {

using Names = std::vector<std::string>;
using Paths = std::vector<fs::path>;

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

// The system clipboard as a program would see it: what Nordend offered, or another program's.
struct FakeClipboard {
    EventLoop* loop{nullptr};
    std::vector<SystemClipboard::Format> formats;
    bool ours{false};
    int cleared{0};
    std::uint64_t generation{0};  // other contents: one more
    std::vector<std::string> received;
    std::function<int(const std::string& type)> on_receive;

    SystemClipboard port() {
        return {.offer =
                    [this](std::vector<SystemClipboard::Format> offered) {
                        formats = std::move(offered);
                        ours = true;
                        ++generation;
                    },
                .clear =
                    [this] {
                        formats.clear();
                        ours = false;
                        ++cleared;
                        ++generation;
                    },
                .owned = [this] { return ours; },
                .generation = [this] { return generation; },
                .types =
                    [this] {
                        std::vector<std::string> types;
                        types.reserve(formats.size());
                        for (const auto& [type, data] : formats) {
                            types.push_back(type);
                        }
                        return types;
                    },
                .read =
                    [this](const std::string& type, SystemClipboard::Done done) {
                        std::optional<std::string> data;
                        for (const auto& [offered, bytes] : formats) {
                            if (offered == type) {
                                data = bytes;
                            }
                        }
                        // Later, as a pipe would answer.
                        loop->post([done = std::move(done), data] { done(data); });
                    },
                .receive =
                    [this](const std::string& type) {
                        received.push_back(type);
                        if (on_receive) {
                            return on_receive(type);
                        }
                        for (const auto& [offered, bytes] : formats) {
                            if (offered == type) {
                                std::array<int, 2> fds{-1, -1};
                                REQUIRE(pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) == 0);
                                const auto [reader, writer] = fds;
                                if (!bytes.empty()) {
                                    CHECK(write(writer, bytes.data(), bytes.size()) ==
                                          static_cast<ssize_t>(bytes.size()));
                                }
                                close(writer);
                                return reader;
                            }
                        }
                        return -1;
                    }};
    }

    // Another program copies these.
    void copy_from_elsewhere(std::vector<SystemClipboard::Format> offered) {
        formats = std::move(offered);
        ours = false;
        ++generation;
    }

    [[nodiscard]] std::string data(std::string_view type) const {
        for (const auto& [offered, bytes] : formats) {
            if (offered == type) {
                return bytes;
            }
        }
        return {};
    }
};

// root/{photos/{P1.ORF, P1.ORF.xmp, P2.ORF}, album/, other/{note.txt}}
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    fs::path trash = dir.path / "Trash";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    FakeClipboard clipboard{.loop = &loop,
                            .formats = {},
                            .ours = false,
                            .cleared = 0,
                            .generation = 0,
                            .received = {},
                            .on_receive = {}};

    Fixture() {
        fs::create_directories(root / "photos");
        fs::create_directories(root / "album");
        fs::create_directories(root / "other");
        for (const char* name :
             {"photos/P1.ORF", "photos/P1.ORF.xmp", "photos/P2.ORF", "other/note.txt"}) {
            std::ofstream{root / name} << name;
        }
        browser.set_home_trash(trash);
        browser.set_system_clipboard(clipboard.port());
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    bool press(const KeyEvent& event) { return browser.key(event, Browser::Clock::now()); }

    void show(const fs::path& folder, const std::string& cursor_on) {
        browser.open(folder);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
        if (!cursor_on.empty()) {
            browser.details().folder()->select_name(cursor_on);
            REQUIRE(run_until(
                loop, [this] { return browser.details().folder()->cursor_entry() != nullptr; }));
        }
    }
};

}  // namespace

TEST_CASE("clipboard: file URIs as GLib writes them, lists as other programs write them") {
    const Paths paths{"/home/me/a b%#?.ORF", "/home/me/caffè.jpg"};
    CHECK(views::uri_list(paths) ==
          "file:///home/me/a%20b%25%23%3F.ORF\r\nfile:///home/me/caff%C3%A8.jpg\r\n");
    CHECK(views::gnome_copied_files(true, paths) ==
          "cut\nfile:///home/me/a%20b%25%23%3F.ORF\nfile:///home/me/caff%C3%A8.jpg");
    CHECK(views::gnome_copied_files(false, paths).starts_with("copy\n"));
    CHECK(views::path_lines(paths) == "/home/me/a b%#?.ORF\n/home/me/caffè.jpg");

    // Back again, whatever the writer.
    const ClipboardFiles read = views::parse_uri_list(views::uri_list(paths));
    CHECK(read.paths == paths);
    CHECK_FALSE(read.cut);
    const std::optional<ClipboardFiles> gnome =
        views::parse_gnome_copied_files(views::gnome_copied_files(true, paths));
    REQUIRE(gnome.has_value());
    CHECK(gnome.value_or(ClipboardFiles{}).cut);
    CHECK(gnome.value_or(ClipboardFiles{}).paths == paths);
    CHECK_FALSE(views::parse_gnome_copied_files("file:///a\n").has_value());
}

TEST_CASE("clipboard: only local files are taken from a URI list") {
    const ClipboardFiles files = views::parse_uri_list(
        "# a comment\r\n"
        "file:///a/b.txt\r\n"
        "\r\n"
        "file://localhost/c/d/\n"
        "FILE:///e\n"
        "file://otherhost/f\n"
        "https://example.com/g.jpg\n"
        "file:///h%00i\n");
    CHECK(files.paths == Paths{"/a/b.txt", "/c/d", "/e"});
    CHECK(files.refused == 3);
}

TEST_CASE("clipboard: Ctrl+C and Ctrl+X offer the files to other programs") {
    Fixture f;
    f.show(f.root / "photos", "P1.ORF");
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    const fs::path p1 = f.root / "photos" / "P1.ORF";
    CHECK(f.clipboard.ours);
    CHECK(f.clipboard.data(views::kGnomeFiles) == "copy\n" + nordend::thumbs::file_uri(p1));
    CHECK(f.clipboard.data(views::kUriList) == nordend::thumbs::file_uri(p1) + "\r\n");
    CHECK(f.clipboard.data(views::kText) == p1.string());
    CHECK(f.clipboard.data(views::kKdeCut).empty());

    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(f.clipboard.data(views::kGnomeFiles).starts_with("cut\n"));
    CHECK(f.clipboard.data(views::kKdeCut) == "1");

    // Nordend's own: Ctrl+V moves them once, then the clipboard is emptied.
    f.show(f.root / "album", "");
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(f.clipboard.cleared == 1);

    // Another program copies: what Nordend took is forgotten, the cut marks go.
    f.show(f.root / "photos", "P2.ORF");
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK_FALSE(f.browser.cut_marks().names.empty());
    f.clipboard.copy_from_elsewhere({{"application/x-moz-custom-clipdata", "opaque"}});
    f.browser.clipboard_lost();
    CHECK(f.browser.cut_marks().names.empty());
    f.show(f.root / "album", "");
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "The clipboard holds no files");
    CHECK(listing(f.root / "album") == Names{"P1.ORF", "P1.ORF.xmp"});
}

TEST_CASE("clipboard: Ctrl+Shift+C copies the shown folder's path as text, whatever is selected") {
    Fixture f;
    const fs::path photos = f.root / "photos";
    f.show(photos, "P1.ORF");
    f.browser.details().folder()->select_all();

    // Files taken before: the text replaces them, Ctrl+V has nothing of Nordend's to paste.
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.press(key(XKB_KEY_C, {.ctrl = true, .shift = true})));
    CHECK(f.clipboard.ours);
    CHECK(f.clipboard.data(views::kText) == photos.string());
    CHECK(f.clipboard.data("UTF8_STRING") == photos.string());
    CHECK(f.clipboard.data("text/plain") == photos.string());
    CHECK(f.clipboard.data(views::kUriList).empty());
    CHECK(f.clipboard.data(views::kGnomeFiles).empty());
    CHECK(f.browser.status_bar().message() == "Copied " + photos.string());
    CHECK(f.browser.details().folder()->selected_count() == 3);  // the selection stays

    // An empty folder too, and the Caps Lock keysym.
    f.show(f.root / "album", "");
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true, .shift = true})));
    CHECK(f.clipboard.data(views::kText) == (f.root / "album").string());
}

TEST_CASE("clipboard: Ctrl+V pastes another program's files: copied, or moved when cut") {
    Fixture f;
    const fs::path p2 = f.root / "photos" / "P2.ORF";
    const fs::path note = f.root / "other" / "note.txt";

    // A URI list from two folders: copied, each from its own.
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kUriList}, views::uri_list(Paths{p2, note})}});
    f.show(f.root / "album", "");
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"P2.ORF", "note.txt"});
    CHECK(fs::exists(p2));
    CHECK(f.clipboard.cleared == 0);

    // GNOME's "cut": moved, sidecar along, and the clipboard emptied.
    const fs::path p1 = f.root / "photos" / "P1.ORF";
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kGnomeFiles}, views::gnome_copied_files(true, Paths{p1})},
         {std::string{views::kUriList}, views::uri_list(Paths{p1})}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF", "note.txt"});
    CHECK(listing(f.root / "photos") == Names{"P2.ORF"});
    CHECK(f.clipboard.cleared == 1);

    // KDE's "cut": a URI list and a type of its own.
    f.clipboard.copy_from_elsewhere({{std::string{views::kUriList}, views::uri_list(Paths{note})},
                                     {std::string{views::kKdeCut}, "1"}});
    f.show(f.root / "photos", "");
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "photos") == Names{"P2.ORF", "note.txt"});
    CHECK(listing(f.root / "other").empty());

    // Not files here.
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kUriList}, "https://example.com/a.jpg\r\n"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "Only files on this computer can be pasted");
}

TEST_CASE("clipboard: the menu's Paste can be chosen when Ctrl+V would paste") {
    Fixture f;
    const auto paste_enabled = [&f] {
        const std::vector<MenuItem>& items = f.browser.context_menu().items();
        const auto it = std::ranges::find(items, std::string{"paste"}, &MenuItem::id);
        REQUIRE(it != items.end());
        const bool enabled = it->enabled;
        f.browser.context_menu().close();
        return enabled;
    };
    const fs::path p2 = f.root / "photos" / "P2.ORF";
    f.show(f.root / "album", "");
    f.browser.details().folder()->set_cursor(std::nullopt);

    // Nothing taken anywhere.
    f.browser.open_menu(10, 10, false);
    CHECK_FALSE(paste_enabled());

    // Another window or program copied files: on empty space and on an entry.
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kGnomeFiles}, views::gnome_copied_files(false, Paths{p2})},
         {std::string{views::kUriList}, views::uri_list(Paths{p2})}});
    f.browser.open_menu(10, 10, false);
    CHECK(paste_enabled());
    f.show(f.root / "photos", "P1.ORF");
    f.browser.open_menu(10, 10, false);
    CHECK(paste_enabled());

    // Picture or text from another program: Ctrl+V saves it as a file.
    f.clipboard.copy_from_elsewhere({{"text/plain", "words"}});
    f.browser.open_menu(10, 10, false);
    CHECK(paste_enabled());
    f.clipboard.copy_from_elsewhere({{"image/png", "png"}});
    f.browser.open_menu(10, 10, false);
    CHECK(paste_enabled());

    // Marked as a password, or an unknown type: Ctrl+V refuses it.
    f.clipboard.copy_from_elsewhere(
        {{"text/plain", "secret"}, {std::string{views::kPasswordHint}, "secret"}});
    f.browser.open_menu(10, 10, false);
    CHECK_FALSE(paste_enabled());
    f.clipboard.copy_from_elsewhere({{"application/x-moz-custom-clipdata", "opaque"}});
    f.browser.open_menu(10, 10, false);
    CHECK_FALSE(paste_enabled());

    // Taken here: Nordend's own offer.
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    f.browser.open_menu(10, 10, false);
    CHECK(paste_enabled());
}

TEST_CASE("clipboard: another program's cut is emptied only once something moved") {
    Fixture f;
    const fs::path note = f.root / "other" / "note.txt";
    f.show(f.root / "album", "");

    // Nothing could move (the file is gone): the cut stays on the clipboard.
    const fs::path gone = f.root / "other" / "gone.txt";
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kGnomeFiles}, views::gnome_copied_files(true, Paths{gone})}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.cleared == 0);
    CHECK_FALSE(f.clipboard.formats.empty());

    // Something else copied while the move ran: that is not emptied.
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kGnomeFiles}, views::gnome_copied_files(true, Paths{note})}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    f.clipboard.copy_from_elsewhere({{"text/plain", "newer"}});
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"note.txt"});
    CHECK(f.clipboard.cleared == 0);
    CHECK(f.clipboard.data("text/plain") == "newer");
}

TEST_CASE("clipboard: Ctrl+V in a name's field pastes the text's first line") {
    Fixture f;
    f.show(f.root / "photos", "P2.ORF");
    f.clipboard.copy_from_elsewhere({{"UTF8_STRING", "Lake\tComo\nsecond line"}});
    CHECK(f.press(key(XKB_KEY_F2)));
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    // F2 selects the name without its extension: the pasted text takes its place.
    CHECK(f.browser.name_editor().field().text() == "LakeComo.ORF");
    // Ctrl+Z gives the name back as it was.
    CHECK(f.press(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(f.browser.name_editor().field().text() == "P2.ORF");
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE("clipboard: Ctrl+C and Ctrl+X in a name's field copy and cut its selection as text") {
    Fixture f;
    f.show(f.root / "photos", "P2.ORF");
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    REQUIRE_FALSE(f.browser.cut_marks().names.empty());
    CHECK(f.press(key(XKB_KEY_F2)));
    const nordend::ui::TextField& field = f.browser.name_editor().field();

    // F2 selects the name without its extension: Ctrl+C offers it as text, not the file.
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.clipboard.ours);
    CHECK(f.clipboard.data(views::kText) == "P2");
    CHECK(f.clipboard.data("UTF8_STRING") == "P2");
    CHECK(f.clipboard.data("text/plain") == "P2");
    CHECK(f.clipboard.data(views::kGnomeFiles).empty());
    CHECK(f.browser.cut_marks().names.empty());
    CHECK(f.browser.status_bar().message() == "Copied 2 characters");
    CHECK(field.text() == "P2.ORF");

    // Ctrl+X takes it out; one Ctrl+Z brings it back.
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(field.text() == ".ORF");
    CHECK(f.clipboard.data(views::kText) == "P2");
    CHECK(f.press(key(XKB_KEY_z, {.ctrl = true})));
    CHECK(field.text() == "P2.ORF");

    // Nothing selected: the keys are the field's all the same, and nothing changes.
    CHECK(f.press(key(XKB_KEY_End)));
    f.clipboard.copy_from_elsewhere({{"text/plain", "kept"}});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK_FALSE(f.clipboard.ours);
    CHECK(f.clipboard.data("text/plain") == "kept");
    CHECK(field.text() == "P2.ORF");

    // What was cut pastes back.
    CHECK(f.press(key(XKB_KEY_a, {.ctrl = true})));
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(field.text().empty());
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(field.text() == "P2.ORF");
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE("clipboard: while a rename is on its way Ctrl+X leaves the name, Ctrl+C still copies") {
    Fixture f;
    f.show(f.root / "photos", "P2.ORF");
    CHECK(f.press(key(XKB_KEY_F2)));
    f.browser.name_editor().paste("P3");
    const nordend::ui::TextField& field = f.browser.name_editor().field();
    REQUIRE(field.text() == "P3.ORF");
    CHECK(f.press(key(XKB_KEY_Home, {.shift = true})));
    CHECK(f.press(key(XKB_KEY_Return)));
    REQUIRE(f.browser.name_editor().busy());

    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(field.text() == "P3.ORF");
    CHECK_FALSE(f.clipboard.ours);
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.clipboard.data(views::kText) == "P3");
    REQUIRE(f.settle());
    CHECK(listing(f.root / "photos") == Names{"P1.ORF", "P1.ORF.xmp", "P3.ORF"});
}

TEST_CASE(
    "clipboard: in the save bar's name Ctrl+C and Ctrl+X take its text, never the file under the "
    "cursor") {
    Fixture f;
    Browser::Pick options;
    options.save = true;
    options.name = "caffè.jpg";
    f.browser.set_pick(std::move(options), [](auto&&...) {}, [] {});
    f.show(f.root / "photos", "P2.ORF");
    REQUIRE(f.browser.pick_bar().name_focused());

    // The stem is selected.
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.clipboard.data(views::kText) == "caffè");
    CHECK(f.clipboard.data(views::kGnomeFiles).empty());
    CHECK(f.browser.status_bar().message() == "Copied 5 characters");
    CHECK(f.browser.cut_marks().names.empty());
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(f.browser.pick_bar().name() == ".jpg");
    CHECK(f.browser.cut_marks().names.empty());

    // Nothing selected: still the field's keys, the file left alone.
    CHECK(f.press(key(XKB_KEY_End)));
    f.clipboard.copy_from_elsewhere({{"text/plain", "kept"}});
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    CHECK(f.press(key(XKB_KEY_x, {.ctrl = true})));
    CHECK(f.clipboard.data("text/plain") == "kept");
    CHECK(f.clipboard.data(views::kGnomeFiles).empty());
    CHECK(f.browser.cut_marks().names.empty());
    CHECK(f.browser.pick_bar().name() == ".jpg");
}

TEST_CASE("clipboard: a new folder's name made from the save bar takes Ctrl+V, not the save bar") {
    Fixture f;
    Browser::Pick options;
    options.save = true;
    options.name = "caffè.jpg";
    f.browser.set_pick(std::move(options), [](auto&&...) {}, [] {});
    f.show(f.root / "photos", "P2.ORF");
    CHECK(f.press(key(XKB_KEY_N, {.ctrl = true, .shift = true})));
    REQUIRE(f.settle());
    REQUIRE(f.browser.name_editor().active());
    REQUIRE(f.browser.pick_bar().name_focused());  // the save bar keeps its focus meanwhile

    f.clipboard.copy_from_elsewhere({{"text/plain", "Trip"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.name_editor().field().text() == "Trip");
    CHECK(f.browser.pick_bar().name() == "caffè.jpg");
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE("clipboard: Ctrl+V saves a picture as a file, numbers taken names, and Ctrl+Z trashes") {
    Fixture f;
    f.show(f.root / "album", "");
    const std::string png = std::string{"\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16} + "pixels";
    f.clipboard.copy_from_elsewhere({{"image/jpeg", "jpeg"}, {"image/png", png}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received == Names{"image/png"});  // lossless first
    CHECK(listing(f.root / "album") == Names{"Pasted image.png"});
    CHECK(nordend::core::read_text_file(f.root / "album" / "Pasted image.png").text == png);
    REQUIRE(run_until(f.loop, [&] {
        return f.browser.details().folder()->selected_names() == Names{"Pasted image.png"};
    }));

    // Taken name: numbered, and Ctrl+Z moves it to the trash.
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"Pasted image 2.png", "Pasted image.png"});
    CHECK(f.press(key(XKB_KEY_z, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"Pasted image.png"});
    CHECK(listing(f.trash / "files") == Names{"Pasted image 2.png"});

    // Bytes that are not a known picture are not kept.
    f.clipboard.copy_from_elsewhere({{"image/png", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() ==
          "The clipboard image is in a format Nordend does not know");
    CHECK(listing(f.root / "album") == Names{"Pasted image.png"});
}

TEST_CASE("clipboard: Ctrl+V saves text as a file; files win over a picture") {
    Fixture f;
    f.show(f.root / "album", "");
    const std::string text = "zażółć gęślą jaźń\n";
    f.clipboard.copy_from_elsewhere(
        {{"text/html", "<p>x</p>"}, {std::string{views::kText}, text}, {"text/plain", "fallback"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received == Names{std::string{views::kText}});
    CHECK(listing(f.root / "album") == Names{"Pasted text.txt"});
    CHECK(nordend::core::read_text_file(f.root / "album" / "Pasted text.txt").text == text);
    REQUIRE(run_until(f.loop, [&] {
        return f.browser.details().folder()->selected_names() == Names{"Pasted text.txt"};
    }));

    // Taken name: numbered, and Ctrl+Z trashes it.
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"Pasted text 2.txt", "Pasted text.txt"});
    CHECK(f.press(key(XKB_KEY_z, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(listing(f.root / "album") == Names{"Pasted text.txt"});
    CHECK(listing(f.trash / "files") == Names{"Pasted text 2.txt"});

    // Files alongside a picture: the files win, the picture is never requested.
    const fs::path p2 = f.root / "photos" / "P2.ORF";
    const std::string png = std::string{"\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16} + "pixels";
    f.clipboard.received.clear();
    f.clipboard.copy_from_elsewhere(
        {{std::string{views::kUriList}, views::uri_list(Paths{p2})}, {"image/png", png}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received.empty());
    CHECK(listing(f.root / "album") == Names{"P2.ORF", "Pasted text.txt"});
}

TEST_CASE("clipboard: text marked as a password is never saved to disk") {
    Fixture f;
    f.show(f.root / "album", "");
    f.clipboard.copy_from_elsewhere({{std::string{views::kText}, "hunter2"},
                                     {"text/plain", "hunter2"},
                                     {std::string{views::kPasswordHint}, "secret"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received.empty());
    CHECK(listing(f.root / "album").empty());

    // An active text field (Ctrl+L) still pastes into the field, never as a file.
    CHECK(f.press(key(XKB_KEY_l, {.ctrl = true})));
    REQUIRE(f.browser.path_entry().active());
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.path_entry().field().text() == "hunter2");
    CHECK(listing(f.root / "album").empty());
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE(
    "clipboard: copying from an archive does not paste its paths as a file in another window") {
    nordend::fs::forget_archive_trees();
    Fixture f;
    const fs::path archive = f.root / "basic.zip";
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", archive);
    f.browser.go_to(archive, "a.txt");
    REQUIRE(f.settle());
    CHECK(f.press(key(XKB_KEY_c, {.ctrl = true})));
    REQUIRE(f.clipboard.ours);
    const std::string offered_path = f.clipboard.data(views::kText);
    CHECK(offered_path == (archive / "a.txt").string());
    CHECK(f.clipboard.data(views::kUriList).empty());

    // Another window sees the same offer as foreign: Paste is disabled and Ctrl+V saves nothing.
    const std::vector<SystemClipboard::Format> archive_offer = f.clipboard.formats;
    f.clipboard.copy_from_elsewhere(archive_offer);
    f.browser.clipboard_lost();
    f.show(f.root / "album", "");
    f.browser.open_menu(10, 10, false);
    const std::vector<MenuItem>& items = f.browser.context_menu().items();
    const auto paste_item = std::ranges::find(items, std::string{"paste"}, &MenuItem::id);
    REQUIRE(paste_item != items.end());
    CHECK_FALSE(paste_item->enabled);
    f.browser.context_menu().close();

    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received.empty());
    CHECK(f.browser.status_bar().message() == "The clipboard holds no files");
    CHECK(listing(f.root / "album").empty());

    // Ctrl+L still pastes the offered path into the text field.
    CHECK(f.press(key(XKB_KEY_l, {.ctrl = true})));
    REQUIRE(f.browser.path_entry().active());
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.path_entry().field().text() == offered_path);
    CHECK(listing(f.root / "album").empty());
    CHECK(f.press(key(XKB_KEY_Escape)));
}

TEST_CASE("clipboard: empty, unreadable, oversized and read-only pastes leave nothing behind") {
    Fixture f;
    f.show(f.root / "album", "");

    // Empty stream.
    f.clipboard.copy_from_elsewhere({{"text/plain", ""}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "The clipboard could not be read");
    CHECK(listing(f.root / "album").empty());

    // Unreadable pipe (-1).
    f.clipboard.on_receive = [](const std::string& /*type*/) { return -1; };
    f.clipboard.copy_from_elsewhere({{"text/plain", "hello"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.browser.status_bar().message() == "The clipboard could not be read");
    CHECK(listing(f.root / "album").empty());
    f.clipboard.on_receive = {};

    // Larger than the limit: stream past 1 MiB from a writer thread so pipe capacity never matters.
    constexpr std::size_t kOneMib = std::size_t{1} << 20U;
    f.browser.set_save_limits({.max_bytes = kOneMib, .time = 10s});
    std::jthread writer_thread;
    f.clipboard.on_receive = [&writer_thread](const std::string& /*type*/) {
        std::array<int, 2> fds{-1, -1};
        REQUIRE(pipe2(fds.data(), O_CLOEXEC) == 0);
        const auto [reader, writer] = fds;
        REQUIRE(fcntl(reader, F_SETFL, O_NONBLOCK) == 0);
        writer_thread = std::jthread{[writer] {
            std::array<char, 65536> chunk{};
            chunk.fill('x');
            std::size_t left = kOneMib + 1;
            while (left > 0) {
                const std::size_t n = std::min(left, chunk.size());
                const ssize_t put = write(writer, chunk.data(), n);
                if (put < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                left -= static_cast<std::size_t>(put);
            }
            close(writer);
        }};
        return reader;
    };
    f.clipboard.copy_from_elsewhere({{"text/plain", "oversized"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    if (writer_thread.joinable()) {
        writer_thread.join();
    }
    f.clipboard.on_receive = {};
    CHECK(f.browser.status_bar().message() == "The clipboard holds more than 1 MiB");
    CHECK(listing(f.root / "album").empty());

    // Trash refuses pasting.
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    f.clipboard.received.clear();
    f.clipboard.copy_from_elsewhere({{"text/plain", "hello"}});
    CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
    REQUIRE(f.settle());
    CHECK(f.clipboard.received.empty());

    // Read-only folder reports the error and leaves nothing behind.
    if (::geteuid() != 0) {
        const fs::path locked = f.root / "locked";
        fs::create_directories(locked);
        REQUIRE(::chmod(locked.c_str(), 0555) == 0);
        f.show(locked, "");
        f.clipboard.copy_from_elsewhere({{"text/plain", "hello"}});
        CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
        REQUIRE(f.settle());
        CHECK(f.browser.status_bar().message().starts_with("Cannot save the clipboard in locked:"));
        CHECK(listing(locked).empty());
        CHECK(::chmod(locked.c_str(), 0755) == 0);
    }
}

TEST_CASE("clipboard: changing folder, closing a tab or closing the window mid-paste stays safe") {
    const auto open_pipe = [](int& writer_out) {
        std::array<int, 2> fds{-1, -1};
        REQUIRE(pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) == 0);
        const auto [reader, writer] = fds;
        writer_out = writer;
        return reader;
    };
    const auto finish_pipe = [](int& writer, std::string_view bytes) {
        REQUIRE(writer >= 0);
        CHECK(write(writer, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
        close(std::exchange(writer, -1));
    };

    SUBCASE("folder changed while saving") {
        Fixture f;
        f.show(f.root / "album", "");
        int writer = -1;
        f.clipboard.on_receive = [&](const std::string& /*type*/) { return open_pipe(writer); };
        f.clipboard.copy_from_elsewhere({{"text/plain", "ignored"}});
        CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
        REQUIRE(writer >= 0);
        f.browser.open(f.root / "other");
        REQUIRE(run_until(
            f.loop, [&] { return f.browser.details().folder()->path() == f.root / "other"; }));
        finish_pipe(writer, "kept in album");
        REQUIRE(f.settle());
        CHECK(nordend::core::read_text_file(f.root / "album" / "Pasted text.txt").text ==
              "kept in album");
        CHECK(listing(f.root / "other") == Names{"note.txt"});
    }

    SUBCASE("tab closed while saving") {
        Fixture f;
        f.show(f.root / "other", "");
        f.browser.new_tab();
        f.show(f.root / "album", "");
        REQUIRE(f.browser.tab_count() == 2);
        int writer = -1;
        f.clipboard.on_receive = [&](const std::string& /*type*/) { return open_pipe(writer); };
        f.clipboard.copy_from_elsewhere({{"text/plain", "ignored"}});
        CHECK(f.press(key(XKB_KEY_v, {.ctrl = true})));
        REQUIRE(writer >= 0);
        CHECK(f.press(key(XKB_KEY_w, {.ctrl = true})));
        REQUIRE(f.browser.tab_count() == 1);
        finish_pipe(writer, "kept after tab close");
        REQUIRE(f.settle());
        CHECK(nordend::core::read_text_file(f.root / "album" / "Pasted text.txt").text ==
              "kept after tab close");
    }

    SUBCASE("window closed while saving") {
        const TempDir dir;
        const fs::path album = dir.path / "album";
        fs::create_directories(album);
        EventLoop loop;
        nordend::core::WorkerPool pool{loop, 2};
        nordend::fs::DirectoryWatcher watcher{loop};
        int writer = -1;
        FakeClipboard clipboard{
            .loop = &loop,
            .formats = {},
            .ours = false,
            .cleared = 0,
            .generation = 0,
            .received = {},
            .on_receive = [&](const std::string& /*type*/) { return open_pipe(writer); }};
        clipboard.copy_from_elsewhere({{"text/plain", "ignored"}});
        auto browser = std::make_unique<Browser>(
            loop, pool, watcher, nordend::fs::MimeDatabase::load(), [] {},
            [](nordend::ui::CursorShape /*shape*/) {});
        browser->set_system_clipboard(clipboard.port());
        browser->open(album);
        browser->set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
        CHECK(browser->key(key(XKB_KEY_v, {.ctrl = true}), Browser::Clock::now()));
        REQUIRE(writer >= 0);
        browser.reset();
        finish_pipe(writer, "kept after window close");
        REQUIRE(run_until(loop, [&] { return fs::exists(album / "Pasted text.txt"); }));
        CHECK(nordend::core::read_text_file(album / "Pasted text.txt").text ==
              "kept after window close");
    }
}
