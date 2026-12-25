#include <GLES3/gl3.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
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
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::SortKey;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::DetailsView;
using nordend::views::Folder;
using Field = DetailsView::Field;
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

void write(const fs::path& file, std::size_t bytes) {
    std::ofstream{file} << std::string(bytes, 'x');
}

std::string cursor_name(const Folder& folder) {
    const nordend::fs::Entry* entry = folder.cursor_entry();
    return entry == nullptr ? std::string{} : entry->name;
}

std::vector<std::string> names(const Folder& folder) {
    std::vector<std::string> out;
    for (const nordend::fs::Entry& entry : folder.entries()) {
        out.push_back(entry.name);
    }
    return out;
}

// root/{alpha/{inner.txt}, gamma/, a.md (10 bytes), b.txt (100), c.txt (1)}
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    DetailsView& details = browser.details();

    Fixture() {
        fs::create_directories(root / "alpha");
        fs::create_directories(root / "gamma");
        write(root / "alpha" / "inner.txt", 1);
        write(root / "a.md", 10);
        write(root / "b.txt", 100);
        write(root / "c.txt", 1);
        browser.open(root);
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    void press(xkb_keysym_t key, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = key;
        event.modifiers = modifiers;
        browser.key(event, Browser::Clock::now());
    }
};

}  // namespace

TEST_CASE("details: Ctrl+3 shows the same folder, cursor and selection; every view switches") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_Down);                   // alpha
    f.press(XKB_KEY_Down, {.shift = true});  // alpha, gamma
    const std::shared_ptr<Folder> folder = f.browser.columns().focused_folder();

    f.press(XKB_KEY_3, {.ctrl = true});
    REQUIRE(f.browser.mode() == Browser::Mode::details);
    CHECK(f.details.folder() == folder);  // the same object: nothing reloads
    CHECK(cursor_name(*folder) == "gamma");
    CHECK(folder->selected_names() == std::vector<std::string>{"alpha", "gamma"});

    f.press(XKB_KEY_Down);  // a.md, alone
    CHECK(folder->selected_names() == std::vector<std::string>{"a.md"});
    f.press(XKB_KEY_2, {.ctrl = true});  // straight to the grid
    REQUIRE(f.browser.mode() == Browser::Mode::grid);
    CHECK(f.browser.grid().folder() == folder);
    f.press(XKB_KEY_3, {.ctrl = true});  // and back
    CHECK(f.details.folder() == folder);
    CHECK(cursor_name(*folder) == "a.md");
    f.press(XKB_KEY_1, {.ctrl = true});
    REQUIRE(f.browser.mode() == Browser::Mode::columns);
    CHECK(f.browser.columns().focused_folder() == folder);
}

TEST_CASE("details: sorting by a column, again reversed; the cursor stays on its entry") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_3, {.ctrl = true});
    const std::shared_ptr<Folder> folder = f.details.folder();
    REQUIRE(folder != nullptr);
    CHECK(names(*folder) == std::vector<std::string>{"alpha", "gamma", "a.md", "b.txt", "c.txt"});
    f.press(XKB_KEY_End);  // c.txt

    f.details.sort_by(Field::size);
    CHECK(folder->order().key == SortKey::size);
    CHECK_FALSE(folder->order().descending);
    // Folders first, then 1, 10 and 100 bytes.
    CHECK(names(*folder) == std::vector<std::string>{"alpha", "gamma", "c.txt", "a.md", "b.txt"});
    CHECK(cursor_name(*folder) == "c.txt");
    CHECK(folder->cursor() == 2);

    f.details.sort_by(Field::size);  // the same title again: largest first
    CHECK(folder->order().descending);
    CHECK(names(*folder) == std::vector<std::string>{"gamma", "alpha", "b.txt", "a.md", "c.txt"});
    CHECK(cursor_name(*folder) == "c.txt");

    f.details.sort_by(Field::type);  // text/markdown before text/plain
    CHECK(names(*folder) == std::vector<std::string>{"alpha", "gamma", "a.md", "b.txt", "c.txt"});

    // The columns show the folder as sorted; a folder the details open is sorted the same way.
    f.details.sort_by(Field::modified);
    f.press(XKB_KEY_Home);  // alpha or gamma: either is a folder
    f.press(XKB_KEY_Right);
    REQUIRE(f.settle());
    CHECK(f.details.folder()->order().key == SortKey::modified);
    f.press(XKB_KEY_1, {.ctrl = true});
    CHECK(f.browser.columns().focused_folder()->order().key == SortKey::modified);
}

TEST_CASE("details: Right and Enter open a folder, Left and Backspace the parent") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_3, {.ctrl = true});
    f.press(XKB_KEY_Down);  // alpha
    f.press(XKB_KEY_Right);
    REQUIRE(f.settle());
    REQUIRE(f.details.folder() != nullptr);
    CHECK(f.details.folder()->path() == f.root / "alpha");
    CHECK_FALSE(f.details.folder()->cursor());  // a folder opens with no cursor

    f.press(XKB_KEY_Left);
    REQUIRE(f.settle());
    CHECK(f.details.folder()->path() == f.root);
    CHECK(cursor_name(*f.details.folder()) == "alpha");  // where we were

    f.press(XKB_KEY_Return);
    REQUIRE(f.settle());
    CHECK(f.details.folder()->path() == f.root / "alpha");
    f.press(XKB_KEY_BackSpace);
    REQUIRE(f.settle());
    CHECK(f.details.folder()->path() == f.root);
    // Default widths before any layout; the name gets what is left once drawn.
    CHECK(f.details.width(Field::size) > 0.0F);
}

TEST_CASE("info pane: Ctrl+I hides and shows it in the grid and the details; nothing moves") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_Down);                   // alpha
    f.press(XKB_KEY_Down, {.shift = true});  // alpha, gamma
    const std::shared_ptr<Folder> folder = f.browser.columns().focused_folder();
    CHECK(f.browser.info_visible());  // shown at start

    f.press(XKB_KEY_i, {.ctrl = true});
    CHECK_FALSE(f.browser.info_visible());
    CHECK_FALSE(f.browser.grid().info_visible());
    CHECK_FALSE(f.details.info_visible());
    // The columns keep theirs: it is their last column.
    CHECK(cursor_name(*folder) == "gamma");
    CHECK(folder->selected_names() == std::vector<std::string>{"alpha", "gamma"});

    f.press(XKB_KEY_3, {.ctrl = true});  // the setting goes along
    CHECK_FALSE(f.details.info_visible());
    f.press(XKB_KEY_I, {.ctrl = true});  // the keysym with Caps Lock on
    CHECK(f.browser.info_visible());
    CHECK(f.details.info_visible());
    CHECK(f.details.folder() == folder);
    CHECK(folder->selected_names() == std::vector<std::string>{"alpha", "gamma"});
}

TEST_CASE("info pane: its width stays within limits and leaves the view room") {
    Fixture f;
    nordend::views::InfoPane& pane = f.browser.info_pane();
    using nordend::views::InfoPane;
    CHECK(pane.width() == InfoPane::kWidth);
    pane.set_width(5000.0F);
    CHECK(pane.width() == InfoPane::kMaxWidth);
    pane.set_width(10.0F);
    CHECK(pane.width() == InfoPane::kMinWidth);

    pane.set_width(500.0F);
    CHECK(pane.width_in(2000.0F) == 500.0F);
    CHECK(pane.width_in(700.0F) == 700.0F - InfoPane::kMinContent);  // narrowed for the view
    CHECK(pane.width_in(500.0F) == 0.0F);  // not even the narrowest fits: left out
}

TEST_CASE("details: every other row is tinted only while alternate_rows is on") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 600;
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
    REQUIRE(f.settle());
    f.press(XKB_KEY_3, {.ctrl = true});
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::time_point{});
        renderer.end_frame();
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    const auto tinted_bands = [&] {
        f.browser.set_alternate_rows(false);
        const std::vector<std::uint8_t> plain = draw();
        f.browser.set_alternate_rows(true);
        const std::vector<std::uint8_t> tinted = draw();
        std::vector<int> bands;
        bool inside = false;
        for (std::size_t line = 0; line < plain.size(); line += std::size_t{width} * 4) {
            const auto first = static_cast<std::ptrdiff_t>(line);
            const bool changed = !std::equal(plain.begin() + first,
                                             plain.begin() + first + (std::ptrdiff_t{width} * 4),
                                             tinted.begin() + first);
            if (changed && !inside) {
                bands.push_back(0);
            }
            if (changed) {
                ++bands.back();
            }
            inside = changed;
        }
        return bands;
    };
    constexpr int row = static_cast<int>(DetailsView::kRowHeight);
    draw();
    const std::vector<std::uint8_t> plain = draw();
    CHECK(tinted_bands() == std::vector<int>{row, row});

    f.browser.set_alternate_rows(false);
    CHECK(draw() == plain);

    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down);
    REQUIRE(f.details.folder()->selected_names() == std::vector<std::string>{"gamma"});
    CHECK(tinted_bands() == std::vector<int>{row});
}

TEST_CASE("info pane: a folder's size, or a selection's, is added up once the cursor rests") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 600;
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
    REQUIRE(f.settle());
    write(f.root / "alpha" / "more.txt", 2000);
    fs::create_directories(f.root / "alpha" / "deeper");
    write(f.root / "alpha" / "deeper" / "last.txt", 30);
    f.press(XKB_KEY_3, {.ctrl = true});
    if (!f.browser.info_visible()) {
        f.press(XKB_KEY_I, {.ctrl = true});
    }
    const nordend::views::InfoPane& pane = f.browser.info_pane();
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };

    f.press(XKB_KEY_Down);  // alpha
    REQUIRE(cursor_name(*f.browser.columns().focused_folder()) == "alpha");
    draw();
    CHECK_FALSE(pane.folder_size());  // not before kMeasureDelay
    f.press(XKB_KEY_Down);            // gamma: alpha's count never starts
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.folder_size_done(); }));
    CHECK(pane.folder_size()->entries() == 1);  // gamma, empty
    CHECK(pane.folder_size()->bytes == 0);

    f.press(XKB_KEY_Up);  // alpha
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.folder_size_done(); }));
    const nordend::fs::Tally& alpha = *pane.folder_size();
    CHECK(alpha.files == 3);
    CHECK(alpha.folders == 2);
    CHECK(alpha.bytes == 1 + 2000 + 30);
    CHECK(alpha.complete());
    draw();  // the rows drawn with the sum

    // Several selected, folders among them: all of it added up.
    f.press(XKB_KEY_Down, {.shift = true});  // alpha, gamma
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.folder_size_done(); }));
    CHECK(pane.folder_size()->folders == 3);
    CHECK(pane.folder_size()->bytes == 1 + 2000 + 30);
    f.press(XKB_KEY_Down, {.shift = true});  // and a.md
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.folder_size_done(); }));
    CHECK(pane.folder_size()->files == 4);
    CHECK(pane.folder_size()->bytes == 1 + 2000 + 30 + 10);
    draw();

    f.press(XKB_KEY_Down);  // b.txt alone: a file, no count
    draw();
    CHECK_FALSE(pane.folder_size());
    f.press(XKB_KEY_Down, {.shift = true});  // b.txt, c.txt: files only, their sizes as listed
    draw();
    CHECK_FALSE(pane.folder_size());
}

TEST_CASE("info pane: trash without selection shows Trash without probing disk") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 600;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    };

    const RestoreTrash restore{nordend::fs::trash_sources()};
    const TempDir trash_root;
    const fs::path trash_dir = trash_root.path / "Trash";
    fs::create_directories(trash_dir / "files");
    fs::create_directories(trash_dir / "info");
    std::ofstream{trash_dir / "files" / "gone.txt"} << "hello";
    std::ofstream{trash_dir / "info" / "gone.txt.trashinfo"}
        << "[Trash Info]\nPath=/tmp/gone.txt\nDeletionDate=2026-12-20T10:00:00\n";
    nordend::fs::set_trash_sources(
        {.home = trash_dir, .tops = std::vector<fs::path>{}, .uid = ::geteuid()});

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    Fixture f;
    REQUIRE(f.settle());
    f.browser.set_home_trash(trash_dir);
    f.press(XKB_KEY_3, {.ctrl = true});
    if (!f.browser.info_visible()) {
        f.press(XKB_KEY_I, {.ctrl = true});
    }
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    REQUIRE(f.details.folder()->entries().size() == 1);
    REQUIRE(f.details.folder()->cursor_entry() == nullptr);

    const nordend::views::InfoPane& pane = f.browser.info_pane();
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };

    draw();
    CHECK_FALSE(pane.loading());
    CHECK(pane.summary() == nullptr);
    CHECK(pane.shown_name() == "Trash");
    CHECK(pane.shown_icon() == "trash");
    CHECK_FALSE(pane.has_toggle());

    // Selecting an item in the trash still summarizes that file as before.
    f.press(XKB_KEY_Down);
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.summary() != nullptr; }));
    CHECK(pane.summary()->info.error.empty());
    draw();
    CHECK(pane.shown_name() == "gone.txt");
    CHECK(pane.has_toggle());
}

TEST_CASE("details view: shows model.problem() instead of raw errno message") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 600;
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
    REQUIRE(f.settle());
    f.press(XKB_KEY_3, {.ctrl = true});

    const fs::path archive = fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip";
    f.browser.open(archive / "no_such_folder");
    REQUIRE(f.settle());
    REQUIRE(f.details.folder()->model().error());
    REQUIRE(f.details.folder()->model().problem() == "no such folder in the archive");

    renderer.begin_frame(width, height, 1.0F, {});
    f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                   Browser::Clock::now());
    renderer.end_frame();
    CHECK(f.details.shown_error() == "no such folder in the archive");
}

TEST_CASE("info pane: multi-selection measures real paths in trash and skips disk in archives") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 600;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    };

    const RestoreTrash restore{nordend::fs::trash_sources()};
    const TempDir trash_root;
    const fs::path trash_dir = trash_root.path / "Trash";
    fs::create_directories(trash_dir / "files" / "box");
    fs::create_directories(trash_dir / "info");
    std::ofstream{trash_dir / "files" / "box" / "inside.txt"} << std::string(100, 'a');
    std::ofstream{trash_dir / "files" / "lone.txt"} << std::string(25, 'b');
    std::ofstream{trash_dir / "info" / "box.trashinfo"}
        << "[Trash Info]\nPath=/tmp/box\nDeletionDate=2026-12-20T10:00:00\n";
    std::ofstream{trash_dir / "info" / "lone.txt.trashinfo"}
        << "[Trash Info]\nPath=/tmp/lone.txt\nDeletionDate=2026-12-20T10:00:00\n";
    nordend::fs::set_trash_sources(
        {.home = trash_dir, .tops = std::vector<fs::path>{}, .uid = ::geteuid()});

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    Fixture f;
    REQUIRE(f.settle());
    f.browser.set_home_trash(trash_dir);
    f.press(XKB_KEY_3, {.ctrl = true});
    if (!f.browser.info_visible()) {
        f.press(XKB_KEY_I, {.ctrl = true});
    }

    const nordend::views::InfoPane& pane = f.browser.info_pane();
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };

    // Trash: selecting folder + file measures their real paths on disk.
    f.browser.open(nordend::fs::trash_path());
    REQUIRE(f.settle());
    REQUIRE(f.details.folder()->entries().size() == 2);
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down, {.shift = true});
    draw();
    REQUIRE(run_until(f.loop, [&] { return pane.folder_size_done(); }));
    REQUIRE(pane.folder_size().has_value());
    CHECK(pane.folder_size()->complete());
    CHECK(pane.folder_size()->folders == 1);
    CHECK(pane.folder_size()->files == 2);
    CHECK(pane.folder_size()->bytes == 125);

    // Archive: selecting a folder and a file must not start a disk measurement.
    const fs::path archive = fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip";
    f.browser.open(archive);
    REQUIRE(f.settle());
    REQUIRE(f.details.folder()->entries().size() >= 2);
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down, {.shift = true});
    REQUIRE(f.details.folder()->summary().folders >= 1);
    draw();
    CHECK_FALSE(pane.folder_size().has_value());
    CHECK_FALSE(pane.folder_size_done());
}
