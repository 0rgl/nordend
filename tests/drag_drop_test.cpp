#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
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
#include "nordend/fs/places.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/clipboard.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "nordend/views/folder_tree.hpp"
#include "nordend/views/sidebar.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::DropEvent;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::views::Browser;
using nordend::views::GridView;
using nordend::views::ViewHit;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

constexpr std::int32_t kWidth = 1000;
constexpr std::int32_t kHeight = 700;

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

Names listing(const fs::path& directory) {
    Names names;
    std::error_code ignored;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory, ignored}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

// The GL context the drawing needs; nullopt where the platform has none (the tests then stop).
std::unique_ptr<nordend::ui::Offscreen> offscreen() {
    try {
        return std::make_unique<nordend::ui::Offscreen>(kWidth, kHeight);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

// What the app's Wayland side would do, recorded.
struct FakeDnd {
    std::vector<nordend::views::DragAndDrop::Format> started;
    int cancelled{0};
    int finished{0};
    std::vector<std::string> types;
    std::uint32_t source_actions{0};
    std::uint32_t action{0};
    std::optional<std::string> accepted;  // the type taken where the pointer is
    std::uint32_t accepted_actions{0};
    std::optional<std::string> data;    // what a read of another program's drop gives
    std::string content;                // what comes through the pipe for its other types
    std::vector<std::string> received;  // the types asked through a pipe
    std::vector<bool> taken;            // each finished drop: taken as agreed, or let go
    Modifiers modifiers;
};

// root/{album/, photos/{P1.ORF, P1.ORF.xmp, P2.ORF}, sub/inner/}, a trash of its own, drawn
// offscreen so the pointer finds what is shown.
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    fs::path photos = root / "photos";
    fs::path album = root / "album";
    fs::path trash = dir.path / "Trash";
    fs::path bookmarks = dir.path / "config" / "gtk-3.0" / "bookmarks";
    int reloads = 0;  // the places read again after the bookmarks changed
    std::unique_ptr<nordend::ui::Offscreen> gl = offscreen();
    std::unique_ptr<nordend::ui::FontSystem> fonts;
    std::unique_ptr<nordend::ui::Renderer> renderer;
    std::unique_ptr<nordend::ui::IconSet> icons;
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    FakeDnd dnd;

    Fixture() {
        fs::create_directories(photos);
        fs::create_directories(album);
        fs::create_directories(root / "sub" / "inner");
        for (const char* name : {"P1.ORF", "P1.ORF.xmp", "P2.ORF"}) {
            std::ofstream{photos / name} << name;
        }
        browser.set_home_trash(trash);
        browser.set_bookmarks_file(bookmarks);
        browser.set_places_reload([this] {
            ++reloads;
            std::vector<nordend::fs::Place> places = browser.sidebar().places();
            std::erase_if(places, [](const nordend::fs::Place& place) {
                return place.section == nordend::fs::Place::Section::bookmarks;
            });
            for (nordend::fs::Place& place :
                 nordend::fs::parse_bookmarks(nordend::core::read_text_file(bookmarks).text)) {
                places.push_back(std::move(place));
            }
            browser.set_places(std::move(places));
        });
        browser.set_places({{.section = nordend::fs::Place::Section::places,
                             .label = "Album",
                             .path = album,
                             .icon = "folder",
                             .disk = {}},
                            {.section = nordend::fs::Place::Section::places,
                             .label = "Trash",
                             .path = nordend::fs::trash_path(),
                             .icon = "trash",
                             .disk = {}}});
        if (gl) {
            fonts = std::make_unique<nordend::ui::FontSystem>();
            renderer = std::make_unique<nordend::ui::Renderer>(*fonts);
            icons = std::make_unique<nordend::ui::IconSet>(*fonts);
        }
        browser.set_drag_and_drop({
            .start =
                [this](std::vector<nordend::views::DragAndDrop::Format> formats) {
                    dnd.started = std::move(formats);
                },
            .cancel = [this] { ++dnd.cancelled; },
            .types = [this] { return dnd.types; },
            .source_actions = [this] { return dnd.source_actions; },
            .action = [this] { return dnd.action; },
            .accept =
                [this](std::optional<std::string> type, std::uint32_t actions,
                       std::uint32_t /*preferred*/) {
                    dnd.accepted = std::move(type);
                    dnd.accepted_actions = actions;
                },
            .read =
                [this](std::uint64_t /*drop*/, const std::string& /*type*/,
                       nordend::views::DragAndDrop::Done done) {
                    loop.post([this, done = std::move(done)] { done(dnd.data); });
                },
            .receive =
                [this](std::uint64_t /*drop*/, const std::string& type) {
                    dnd.received.push_back(type);
                    std::array<int, 2> fds{-1, -1};
                    REQUIRE(pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) == 0);
                    const auto [reader, writer] = fds;
                    CHECK(write(writer, dnd.content.data(), dnd.content.size()) ==
                          static_cast<ssize_t>(dnd.content.size()));
                    close(writer);
                    return reader;
                },
            .finish =
                [this](std::uint64_t /*drop*/, bool taken) {
                    ++dnd.finished;
                    dnd.taken.push_back(taken);
                },
            .modifiers = [this] { return dnd.modifiers; },
        });
    }

    void draw() {
        renderer->begin_frame(kWidth, kHeight, 1.0F, {});
        browser.draw(*renderer, {0.0F, 0.0F, kWidth, kHeight}, nordend::theme::Palette{}, *icons,
                     Browser::Clock::now());
        renderer->end_frame();
    }

    bool settle() {
        const bool done = run_until(loop, [this] { return !browser.loading(); });
        draw();
        return done;
    }

    void show(const fs::path& folder, Browser::Mode mode) {
        browser.open(folder);
        browser.set_mode(mode);
        REQUIRE(settle());
    }

    [[nodiscard]] std::optional<ViewHit> hit(float x, float y) {
        switch (browser.mode()) {
            case Browser::Mode::grid:
                return browser.grid().hit(x, y);
            case Browser::Mode::details:
                return browser.details().hit(x, y);
            case Browser::Mode::columns:
                break;
        }
        return browser.columns().hit(x, y);
    }

    // A point over the entry called name of folder, on its icon or name (name empty: over
    // folder's view, off its entries), as last drawn: the middle of the first line of them.
    std::pair<float, float> point_of(const fs::path& folder, const std::string& name) {
        for (float y = 0.0F; y < kHeight; y += 3.0F) {
            std::vector<float> xs;
            for (float x = 0.0F; x < kWidth; x += 10.0F) {
                const std::optional<ViewHit> found = hit(x, y);
                if (!found || found->folder->path() != folder) {
                    continue;
                }
                if (name.empty() ? !found->entry
                                 : found->entry && found->on_item &&
                                       found->folder->entries()[*found->entry].name == name) {
                    xs.push_back(x);
                }
            }
            if (!xs.empty()) {
                return {xs[xs.size() / 2], y + 6.0F};
            }
        }
        FAIL("nothing shows " << (folder / name));
        return {};
    }

    void pointer(PointerEvent::Kind kind, std::pair<float, float> at, int clicks = 1,
                 Modifiers modifiers = {}) {
        browser.pointer({.kind = kind,
                         .x = at.first,
                         .y = at.second,
                         .button = PointerButton::left,
                         .click_count = clicks,
                         .modifiers = modifiers},
                        Browser::Clock::now());
    }

    // A point on the row or cell of the entry called name of folder, away from its icon and
    // name (where a band starts), as last drawn.
    std::pair<float, float> beside(const fs::path& folder, const std::string& name) {
        for (float y = 0.0F; y < kHeight; y += 3.0F) {
            std::vector<float> xs;
            for (float x = 0.0F; x < kWidth; x += 4.0F) {
                const std::optional<ViewHit> found = hit(x, y);
                if (found && found->folder->path() == folder && found->entry && !found->on_item &&
                    found->folder->entries()[*found->entry].name == name) {
                    xs.push_back(x);
                }
            }
            if (!xs.empty()) {
                return {xs[xs.size() / 2], y + 6.0F};
            }
        }
        FAIL("no room beside " << (folder / name));
        return {};
    }

    // A band from one point to another, the button still down.
    void band(std::pair<float, float> from, std::pair<float, float> to, Modifiers modifiers = {}) {
        pointer(PointerEvent::Kind::motion, from);
        pointer(PointerEvent::Kind::press, from, 1, modifiers);
        pointer(PointerEvent::Kind::motion, {from.first + 2.0F, from.second + 2.0F});
        CHECK_FALSE(browser.banding());  // not yet: a click may move a pixel or two
        pointer(PointerEvent::Kind::motion, to);
        REQUIRE(browser.banding());
        CHECK_FALSE(browser.dragging());
        draw();
    }

    [[nodiscard]] Names selected(const fs::path& folder) {
        std::optional<ViewHit> found;
        for (float y = 0.0F; y < kHeight && !found; y += 3.0F) {
            for (float x = 0.0F; x < kWidth; x += 10.0F) {
                if (std::optional<ViewHit> at = hit(x, y); at && at->folder->path() == folder) {
                    found = std::move(at);
                    break;
                }
            }
        }
        REQUIRE(found);
        return found.value_or(ViewHit{}).folder->selected_names();
    }

    // Presses on the entry and moves past the threshold: a drag starts.
    void drag(const fs::path& folder, const std::string& name) {
        const auto at = point_of(folder, name);
        pointer(PointerEvent::Kind::motion, at);
        pointer(PointerEvent::Kind::press, at);
        pointer(PointerEvent::Kind::motion, {at.first + 12.0F, at.second + 4.0F});
        REQUIRE(browser.dragging());
    }

    // The menu's items, by id.
    [[nodiscard]] Names menu_ids() {
        Names ids;
        for (const nordend::views::MenuItem& item : browser.context_menu().items()) {
            ids.push_back(item.id);
        }
        return ids;
    }

    // Down until the item called id of the open menu is highlighted, then Enter.
    void choose(const std::string& id) {
        for (int i = 0; i < 10; ++i) {
            const std::optional<std::size_t> at = browser.context_menu().highlighted();
            if (at && browser.context_menu().items()[*at].id == id) {
                CHECK(browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
                REQUIRE(settle());
                return;
            }
            browser.key(key(XKB_KEY_Down), Browser::Clock::now());
        }
        FAIL("no item " << id);
    }

    // Moves a drag over the point and drops it there.
    void drop_at(std::pair<float, float> at) {
        browser.drop_event({.kind = DropEvent::Kind::enter, .x = at.first, .y = at.second});
        browser.drop_event({.kind = DropEvent::Kind::motion, .x = at.first, .y = at.second});
        browser.drop_event({.kind = DropEvent::Kind::drop, .x = at.first, .y = at.second});
        browser.drag_ended();
        REQUIRE(settle());
    }
};

}  // namespace

TEST_CASE("grid: fallback icons stay capped and centered with matching hit areas") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::grid);
    auto& grid = f.browser.grid();
    grid.set_info_visible(false);
    nordend::theme::Palette palette;
    palette.primary = nordend::ui::Color::rgb(0xFF0000);     // folder icons
    palette.on_surface = nordend::ui::Color::rgb(0x00FF00);  // names
    for (const int size : {256, 384, 512}) {
        const int full_width =
            size + static_cast<int>((2.0F * GridView::kPadding) + GridView::kCellExtraWidth);
        for (const int width : {200, 280, full_width}) {
            CAPTURE(size);
            CAPTURE(width);
            grid.set_size_index(Browser::grid_index(size));
            f.renderer->begin_frame(kWidth, kHeight, 1.0F, {});
            grid.draw(*f.renderer, {0, 0, static_cast<float>(width), kHeight}, palette, *f.icons,
                      Browser::Clock::now());
            f.renderer->end_frame();
            CHECK(grid.icon_size() == size);  // fitting does not change the saved zoom
            const float center = static_cast<float>(width) / 2.0F;
            const float slot = std::min(static_cast<float>(size), static_cast<float>(width) -
                                                                      (2.0F * GridView::kPadding) -
                                                                      GridView::kCellExtraWidth);
            const float shown = std::min(slot, GridView::kMaxFallbackIconSize);
            const float slot_top = GridView::kPadding + GridView::kIconTop;
            const float icon_top = slot_top + ((slot - shown) / 2.0F);
            const float icon_bottom = icon_top + shown;
            const float icon_left = center - (shown / 2.0F);
            const float icon_y = icon_top + (shown / 2.0F);
            const float name_y =
                slot_top + slot + GridView::kNameGap + (GridView::kTextSize / 2.0F);
            const float row_height = slot + GridView::kCellExtraHeight;
            const auto icon = grid.hit(center, icon_y);
            REQUIRE(icon);
            CHECK(icon.value_or(ViewHit{}).entry == 0);
            CHECK(icon.value_or(ViewHit{}).on_item);
            const auto gutter = grid.hit(icon_left - 1.0F, icon_y);
            REQUIRE(gutter);
            CHECK_FALSE(gutter.value_or(ViewHit{}).on_item);
            const auto name = grid.hit(center, name_y);
            REQUIRE(name);
            CHECK(name.value_or(ViewHit{}).entry == 0);
            CHECK(name.value_or(ViewHit{}).on_item);
            const auto gap = grid.hit(center, GridView::kPadding + row_height - 1.0F);
            REQUIRE(gap);
            CHECK_FALSE(gap.value_or(ViewHit{}).on_item);
            const auto next = grid.hit(center, row_height + slot_top + 1.0F);
            REQUIRE(next);
            CHECK(next.value_or(ViewHit{}).entry == 1);
            CHECK(next.value_or(ViewHit{}).on_item == (shown == slot));
            CHECK_FALSE(grid.hit(static_cast<float>(width), icon_y));

            if (shown < slot) {
                const auto above = grid.hit(center, icon_top - 1.0F);
                REQUIRE(above);
                CHECK_FALSE(above.value_or(ViewHit{}).on_item);
                const auto below = grid.hit(center, icon_bottom + 1.0F);
                REQUIRE(below);
                CHECK_FALSE(below.value_or(ViewHit{}).on_item);
            }

            std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
            glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            int red = 0;
            int left = width;
            int right = 0;
            int top = kHeight;
            int bottom = 0;
            for (int y = 0; y < static_cast<int>(GridView::kPadding + row_height); ++y) {
                for (int x = 0; x < width; ++x) {
                    const auto at = (static_cast<std::size_t>(kHeight - 1 - y) * kWidth +
                                     static_cast<std::size_t>(x)) *
                                    4;
                    if (pixels[at] > 128 && pixels[at + 1] < 32) {
                        ++red;
                        left = std::min(left, x);
                        right = std::max(right, x);
                        top = std::min(top, y);
                        bottom = std::max(bottom, y);
                    }
                }
            }
            CHECK(red > 0);
            CHECK(left >= icon_left);
            CHECK(right < center + (shown / 2.0F));
            CHECK(top >= icon_top);
            CHECK(bottom < icon_bottom);
            CHECK(static_cast<float>(right - left) > shown / 2.0F);
            CHECK(static_cast<float>(bottom - top) > shown / 2.0F);
            CHECK(glGetError() == GL_NO_ERROR);
        }
    }
}

TEST_CASE("drag: a press on an entry moved a few pixels drags the selection") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    CHECK(f.browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now()));
    f.draw();

    // A click on one of them without moving: that one alone, once the button is up.
    const auto at = f.point_of(f.photos, "P2.ORF");
    f.pointer(PointerEvent::Kind::press, at);
    CHECK(f.browser.details().folder()->selected_count() == 3);
    f.pointer(PointerEvent::Kind::release, at);
    CHECK(f.browser.details().folder()->selected_count() == 1);
    CHECK_FALSE(f.browser.dragging());

    CHECK(f.browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now()));
    f.drag(f.photos, "P2.ORF");
    CHECK(f.browser.details().folder()->selected_count() == 3);
    REQUIRE(f.dnd.started.size() == 3);
    CHECK(f.dnd.started[0].first == "text/uri-list");
    const nordend::views::ClipboardFiles offered =
        nordend::views::parse_uri_list(f.dnd.started[0].second);
    CHECK(offered.paths ==
          std::vector<fs::path>{f.photos / "P1.ORF", f.photos / "P1.ORF.xmp", f.photos / "P2.ORF"});
    CHECK(f.dnd.started[1].second == (f.photos / "P1.ORF").string() + "\n" +
                                         (f.photos / "P1.ORF.xmp").string() + "\n" +
                                         (f.photos / "P2.ORF").string());

    // Escape stops it.
    CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
    CHECK(f.dnd.cancelled == 1);
    CHECK_FALSE(f.browser.dragging());
}

TEST_CASE("drag: takes the entry pressed, also when another comes in above it") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    const auto folder = f.browser.details().folder();
    const auto at = f.point_of(f.photos, "P2.ORF");
    const auto press_then = [&](const std::function<void()>& change, std::size_t count) {
        f.pointer(PointerEvent::Kind::motion, at);
        f.pointer(PointerEvent::Kind::press, at);
        REQUIRE(folder->selected_names() == Names{"P2.ORF"});
        change();
        REQUIRE(run_until(f.loop, [&] { return folder->entries().size() == count; }));
        f.pointer(PointerEvent::Kind::motion, {at.first + 12.0F, at.second + 4.0F});
    };
    SUBCASE("another comes in") {
        press_then([&] { std::ofstream{f.photos / "A.txt"} << "a"; }, 4);
        REQUIRE(f.browser.dragging());
        REQUIRE(f.dnd.started.size() == 3);
        CHECK(f.dnd.started[1].second == (f.photos / "P2.ORF").string());
    }
    SUBCASE("it goes: nothing is dragged") {
        press_then([&] { fs::remove(f.photos / "P2.ORF"); }, 2);
        CHECK_FALSE(f.browser.dragging());
    }
}

TEST_CASE("questions: a click on Cancel over a waiting question answers only what is shown") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    f.browser.details().folder()->select_name("P2.ORF");
    nordend::ui::KeyEvent erase;
    erase.keysym = XKB_KEY_Delete;
    erase.modifiers = {.shift = true};
    f.browser.key(erase, Browser::Clock::now());
    REQUIRE(f.browser.confirm_dialog().is_open());
    nordend::fs::Conflict conflict;
    conflict.name = "P2.ORF";
    conflict.destination = f.photos;
    f.browser.conflict_dialog().open(conflict, "photos", [](auto&&...) {});
    f.draw();
    const nordend::ui::Rect cancel = f.browser.confirm_dialog().cancel_button();
    const std::pair<float, float> at{cancel.x + (cancel.width / 2.0F),
                                     cancel.y + (cancel.height / 2.0F)};
    f.pointer(PointerEvent::Kind::press, at);
    CHECK_FALSE(f.browser.confirm_dialog().is_open());
    CHECK(f.browser.conflict_dialog().is_open());
    // The card comes where the buttons were: the second click of a double click is not for it.
    f.draw();
    f.pointer(PointerEvent::Kind::press, at);
    CHECK(f.browser.conflict_dialog().is_open());
    f.browser.conflict_dialog().close();
}

TEST_CASE("drop: onto a folder in the columns moves on the same disk, Ctrl copies; Ctrl+Z") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.browser.reveal(f.root, f.photos / "P2.ORF");
    REQUIRE(f.settle());
    f.drag(f.photos, "P2.ORF");
    const auto album = f.point_of(f.root, "album");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK(f.dnd.accepted == std::optional<std::string>{"text/uri-list"});
    CHECK(f.browser.drop_mark().directory == f.root);
    CHECK(f.browser.drop_mark().name == "album");
    f.drop_at(album);
    CHECK(f.dnd.finished == 1);
    CHECK(listing(f.album) == Names{"P2.ORF"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(f.browser.drop_mark().directory.empty());

    f.dnd.modifiers = {.ctrl = true};
    f.drag(f.photos, "P1.ORF");
    f.drop_at(f.point_of(f.root, "album"));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});

    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE(f.settle());
    CHECK(listing(f.album) == Names{"P2.ORF"});  // the copy went to the trash
}

TEST_CASE("drop: Shift moves, onto the empty part of a view too") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::columns);
    f.browser.columns().focused_folder()->select_name("photos");
    REQUIRE(f.settle());
    f.dnd.modifiers = {.shift = true};
    f.drag(f.photos, "P1.ORF");
    f.drop_at(f.point_of(f.root, ""));  // the root's column, below its rows
    CHECK(listing(f.root) == Names{"P1.ORF", "P1.ORF.xmp", "album", "photos", "sub"});
}

TEST_CASE("drop: not into itself, nor where they already are") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::details);
    f.drag(f.root, "sub");
    const auto sub = f.point_of(f.root, "sub");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = sub.first, .y = sub.second});
    CHECK_FALSE(f.dnd.accepted);
    CHECK(f.browser.drop_mark().directory.empty());
    const auto here = f.point_of(f.root, "");
    f.browser.drop_event({.kind = DropEvent::Kind::motion, .x = here.first, .y = here.second});
    CHECK_FALSE(f.dnd.accepted);
    const auto album = f.point_of(f.root, "album");
    f.browser.drop_event({.kind = DropEvent::Kind::motion, .x = album.first, .y = album.second});
    CHECK(f.dnd.accepted);
    f.browser.drop_event({.kind = DropEvent::Kind::leave, .x = album.first, .y = album.second});
    CHECK(f.browser.drop_mark().directory.empty());
    f.drop_at(sub);  // dropped there all the same: nothing happens
    CHECK(listing(f.root / "sub") == Names{"inner"});
}

TEST_CASE("drag and drop: out of search results, never onto them") {
    for (const Browser::Mode mode :
         {Browser::Mode::details, Browser::Mode::grid, Browser::Mode::columns}) {
        CAPTURE(static_cast<int>(mode));
        Fixture f;
        if (!f.gl) {
            return;
        }
        // Found below root: photos/P1.ORF, photos/P1.ORF.xmp and photos/P2.ORF.
        const fs::path results = nordend::fs::search_path(f.root, "p");
        f.show(results, mode);
        f.drag(results, "photos/P1.ORF");
        REQUIRE_FALSE(f.dnd.started.empty());
        CHECK(f.dnd.started.front().second ==
              nordend::views::uri_list(std::vector<fs::path>{f.photos / "P1.ORF"}));
        // Not onto a folder among them either.
        f.drop_at(f.point_of(results, "photos"));
        CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

        // Another program's file, over a folder found and over the empty part.
        const fs::path outside = f.dir.path / "outside.txt";
        std::ofstream{outside} << "x";
        f.dnd.types = {"text/uri-list"};
        f.dnd.source_actions = 3;
        f.dnd.data = "file://" + outside.string() + "\r\n";
        for (const char* name : {"photos", ""}) {
            CAPTURE(name);
            f.drop_at(f.point_of(results, name));
            CHECK_FALSE(f.dnd.accepted);
            CHECK(f.browser.drop_mark().directory.empty());
        }
        CHECK(fs::exists(outside));
        CHECK(listing(f.root) == Names{"album", "photos", "sub"});
        CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    }
}

TEST_CASE("drop: a result behind a folder made a link since the search stays") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    const fs::path results = nordend::fs::search_path(f.root, "P1.ORF");
    f.show(results, Browser::Mode::details);
    const fs::path outside = f.dir.path / "outside";
    fs::rename(f.photos, outside);
    fs::create_directory_symlink(outside, f.photos);
    f.dnd.modifiers = {.shift = true};
    f.drag(results, "photos/P1.ORF");
    float y = 0.0F;
    while (y < kHeight && (f.browser.sidebar().place_under(40.0F, y) == nullptr ||
                           f.browser.sidebar().place_under(40.0F, y)->path != f.album)) {
        y += 3.0F;
    }
    f.drop_at({40.0F, y});
    REQUIRE(run_until(f.loop,
                      [&f] { return !f.browser.loading() && f.browser.transfers_pending() == 0; }));
    CHECK(listing(f.album).empty());
    CHECK(listing(outside) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK_FALSE(f.browser.status_bar().message().empty());
}

TEST_CASE("drop: files of one name from several folders are all kept, one Ctrl+Z") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    std::ofstream{f.root / "P1.ORF"} << "root";
    std::ofstream{f.root / "sub" / "inner" / "P1.ORF"} << "inner";
    // From search results, then as another window's or program's.
    for (const bool own : {true, false}) {
        CAPTURE(own);
        if (own) {
            const fs::path results = nordend::fs::search_path(f.root, "P1.ORF");
            f.show(results, Browser::Mode::details);
            f.browser.details().folder()->select_all();
            f.dnd.modifiers = {.shift = true};
            f.drag(results, "P1.ORF");
            float y = 0.0F;
            while (y < kHeight && (f.browser.sidebar().place_under(40.0F, y) == nullptr ||
                                   f.browser.sidebar().place_under(40.0F, y)->path != f.album)) {
                y += 3.0F;
            }
            f.drop_at({40.0F, y});
        } else {
            f.show(f.root, Browser::Mode::details);
            f.dnd.types = {"text/uri-list"};
            f.dnd.action = nordend::ui::kDndMove;
            f.dnd.data = nordend::views::uri_list(std::vector<fs::path>{
                f.root / "P1.ORF", f.photos / "P1.ORF", f.root / "sub" / "inner" / "P1.ORF"});
            f.drop_at(f.point_of(f.root, "album"));
        }
        REQUIRE(run_until(
            f.loop, [&f] { return !f.browser.loading() && f.browser.transfers_pending() == 0; }));
        CHECK_FALSE(f.browser.conflict_dialog().is_open());
        CHECK(listing(f.album).size() == 4);  // and a sidecar
        CHECK(listing(f.photos) == Names{"P2.ORF"});
        CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now()));
        REQUIRE(run_until(
            f.loop, [&f] { return !f.browser.loading() && f.browser.transfers_pending() == 0; }));
        CHECK(listing(f.album).empty());
        CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
        CHECK(nordend::core::read_text_file(f.root / "P1.ORF").text == "root");
        CHECK(nordend::core::read_text_file(f.root / "sub" / "inner" / "P1.ORF").text == "inner");
    }
}

TEST_CASE("drop: Alt asks to move, copy or link here; a link is relative, Ctrl+Z trashes it") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::columns);
    f.browser.columns().focused_folder()->select_name("photos");
    REQUIRE(f.settle());

    // Alt held at the drop: a menu, and nothing has moved yet.
    f.dnd.modifiers = {.alt = true};
    f.drag(f.photos, "P2.ORF");
    f.drop_at(f.point_of(f.root, "album"));
    CHECK(f.dnd.finished == 1);
    REQUIRE(f.browser.context_menu().is_open());
    CHECK(f.menu_ids() == Names{"move_here", "copy_here", "link_here"});
    CHECK(listing(f.album).empty());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    f.choose("link_here");
    REQUIRE(run_until(f.loop, [&] { return fs::is_symlink(f.album / "P2.ORF"); }));
    REQUIRE(f.settle());  // recorded for Ctrl+Z: the link is on disk a little before
    CHECK(fs::read_symlink(f.album / "P2.ORF") == fs::path{"../photos/P2.ORF"});
    CHECK(fs::is_regular_file(fs::symlink_status(f.photos / "P2.ORF")));

    // Ctrl+Z moves the link to the trash, never what it leads to; Ctrl+Shift+Z makes it again.
    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE(run_until(f.loop, [&] { return listing(f.album).empty(); }));
    REQUIRE(f.settle());  // the undo recorded, else Ctrl+Shift+Z finds nothing to redo
    CHECK(fs::is_regular_file(fs::symlink_status(f.photos / "P2.ORF")));
    CHECK(f.browser.key(key(XKB_KEY_Z, {.ctrl = true, .shift = true}), Browser::Clock::now()));
    REQUIRE(run_until(f.loop, [&] { return fs::is_symlink(f.album / "P2.ORF"); }));
    REQUIRE(f.settle());

    // Escape: nothing happens.
    f.drag(f.photos, "P1.ORF");
    f.drop_at(f.point_of(f.root, "album"));
    REQUIRE(f.browser.context_menu().is_open());
    CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
    CHECK_FALSE(f.browser.context_menu().is_open());
    REQUIRE(f.settle());
    CHECK(listing(f.album) == Names{"P2.ORF"});

    // Copy Here copies, with Ctrl held too: Alt asks first.
    f.dnd.modifiers = {.ctrl = true, .alt = true};
    f.drag(f.photos, "P1.ORF");
    f.drop_at(f.point_of(f.root, "album"));
    REQUIRE(f.browser.context_menu().is_open());
    f.choose("copy_here");
    REQUIRE(run_until(f.loop, [&] { return listing(f.album).size() == 3; }));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    // Move Here moves.
    f.dnd.modifiers = {.alt = true};
    f.drag(f.photos, "P2.ORF");
    f.drop_at(f.point_of(f.root, "sub"));
    REQUIRE(f.browser.context_menu().is_open());
    f.choose("move_here");
    REQUIRE(run_until(f.loop, [&] { return fs::exists(f.root / "sub" / "P2.ORF"); }));
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp"});
}

TEST_CASE("drop: Alt asks nothing where they already are, and the trash still trashes") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    f.dnd.modifiers = {.alt = true};
    f.drag(f.photos, "P2.ORF");
    f.drop_at(f.point_of(f.photos, ""));  // where it already is
    CHECK_FALSE(f.browser.context_menu().is_open());
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    std::optional<std::pair<float, float>> trash;
    for (float y = 0.0F; y < kHeight && !trash; y += 3.0F) {
        if (const nordend::fs::Place* found = f.browser.sidebar().place_under(40.0F, y);
            found != nullptr && found->path == nordend::fs::trash_path()) {
            trash = std::pair{40.0F, y};
        }
    }
    REQUIRE(trash);
    f.drag(f.photos, "P2.ORF");
    f.drop_at(trash.value_or(std::pair{0.0F, 0.0F}));
    CHECK_FALSE(f.browser.context_menu().is_open());
    CHECK(listing(f.trash / "files") == Names{"P2.ORF"});
}

TEST_CASE("drop: from another program, its files are copied, not its web addresses") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    const fs::path outside = f.dir.path / "Download dir";
    fs::create_directories(outside);
    std::ofstream{outside / "naïve photo.jpg"} << "jpeg";
    f.show(f.root, Browser::Mode::grid);
    f.dnd.types = {"text/uri-list", "text/plain"};
    f.dnd.source_actions = nordend::ui::kDndCopy;
    f.dnd.action = nordend::ui::kDndCopy;
    f.dnd.data = nordend::views::uri_list(std::vector<fs::path>{outside / "naïve photo.jpg"}) +
                 "https://example.com/a.jpg\r\n";
    const auto album = f.point_of(f.root, "album");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK(f.dnd.accepted == std::optional<std::string>{"text/uri-list"});
    CHECK(f.dnd.accepted_actions == nordend::ui::kDndCopy);  // the source allows nothing else
    f.drop_at(album);
    CHECK(listing(f.album) == Names{"naïve photo.jpg"});
    CHECK(listing(outside) == Names{"naïve photo.jpg"});

    CHECK(f.dnd.received.empty());

    // Nordend's drag out of an archive, seen by another window: its paths are no text to save.
    f.dnd.types = {"text/plain;charset=utf-8", "text/plain", "application/x-nordend-archive-drag"};
    f.dnd.accepted = "something";
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK_FALSE(f.dnd.accepted);

    // Neither files nor anything else it could save: a drag finds nowhere to go.
    f.dnd.types = {"application/x-moz-custom-clipdata"};
    f.dnd.accepted.reset();
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK_FALSE(f.dnd.accepted);
}

TEST_CASE("drop: a picture from another program becomes a file; Ctrl+Z trashes it") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::grid);
    // As a browser drags a picture: its address, the picture, the address as text.
    f.dnd.types = {"text/uri-list", "text/plain", "image/jpeg", "image/png"};
    f.dnd.source_actions = nordend::ui::kDndCopy | nordend::ui::kDndMove;
    f.dnd.action = nordend::ui::kDndCopy;
    f.dnd.data = "https://example.com/cat\r\n";
    const std::string png = std::string{"\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16} + "pixels";
    f.dnd.content = png;
    const auto album = f.point_of(f.root, "album");
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return f.dnd.finished == 1; }));
    CHECK(f.dnd.received == Names{"image/png"});  // the lossless one
    CHECK(f.dnd.taken == std::vector<bool>{true});
    CHECK(listing(f.album) == Names{"Dropped image.png"});
    CHECK(nordend::core::read_text_file(f.album / "Dropped image.png").text == png);

    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return f.dnd.finished == 2; }));
    CHECK(listing(f.album) == Names{"Dropped image 2.png", "Dropped image.png"});
    f.browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now());
    REQUIRE(run_until(f.loop, [&f] { return listing(f.album).size() == 1; }));
    CHECK(listing(f.trash / "files") == Names{"Dropped image 2.png"});

    // Bytes that are no picture are not kept.
    f.dnd.content = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return f.dnd.finished == 3; }));
    CHECK(f.browser.status_bar().message() ==
          "The dropped image is in a format Nordend does not know");
    CHECK(listing(f.album) == Names{"Dropped image.png"});
    CHECK_FALSE(f.dnd.taken.back());

    // Agreed as a move, no file moved: the picture is a copy and the source is not told it went.
    f.dnd.content = png;
    f.dnd.action = nordend::ui::kDndMove;
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return f.dnd.finished == 4; }));
    CHECK(listing(f.album) == Names{"Dropped image 2.png", "Dropped image.png"});
    CHECK_FALSE(f.dnd.taken.back());

    // A uri-list that cannot be read: nothing more is asked of the source.
    f.dnd.action = nordend::ui::kDndCopy;
    f.dnd.data.reset();
    f.drop_at(album);
    CHECK(f.dnd.finished == 5);
    CHECK(f.dnd.received.size() == 4);  // none for this drop
    CHECK(f.browser.status_bar().message() == "Nothing could be read from the drop");
}

TEST_CASE("drop: a web address or text from another program is saved as text") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::grid);
    f.dnd.types = {"text/uri-list", "text/plain;charset=utf-8"};
    f.dnd.source_actions = nordend::ui::kDndCopy | nordend::ui::kDndMove;
    f.dnd.action = nordend::ui::kDndCopy;
    f.dnd.data = "# a comment\r\nhttps://example.com/a.jpg\r\n";
    const auto album = f.point_of(f.root, "album");
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return !listing(f.album).empty(); }));
    CHECK(f.dnd.received.empty());
    CHECK(f.dnd.finished == 1);
    CHECK(nordend::core::read_text_file(f.album / "Dropped text.txt").text ==
          "https://example.com/a.jpg\n");

    // Selected text: taken as a copy only, so its program never deletes it.
    f.dnd.types = {"text/html", "text/plain;charset=utf-8", "text/plain"};
    f.dnd.content = "zażółć gęślą jaźń\n";
    f.dnd.accepted.reset();
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK(f.dnd.accepted == std::optional<std::string>{"text/plain;charset=utf-8"});
    CHECK(f.dnd.accepted_actions == nordend::ui::kDndCopy);
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] { return f.dnd.finished == 2; }));
    CHECK(f.dnd.received == Names{"text/plain;charset=utf-8"});
    CHECK(nordend::core::read_text_file(f.album / "Dropped text 2.txt").text == f.dnd.content);
}

TEST_CASE("drop: a picture or text goes into no trash and no bookmarks") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::details);
    std::optional<std::pair<float, float>> trash;
    for (float y = 0.0F; y < kHeight && !trash; y += 3.0F) {
        if (const nordend::fs::Place* found = f.browser.sidebar().place_under(40.0F, y);
            found != nullptr && found->path == nordend::fs::trash_path()) {
            trash = std::pair{40.0F, y};
        }
    }
    REQUIRE(trash);
    const auto at = trash.value_or(std::pair{0.0F, 0.0F});
    f.dnd.types = {"image/png", "text/plain"};
    f.dnd.accepted = "something";
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = at.first, .y = at.second});
    CHECK_FALSE(f.dnd.accepted);
    f.drop_at(at);
    CHECK(f.dnd.received.empty());

    // A web address is no file either: the trash refuses it once read.
    f.dnd.types = {"text/uri-list", "image/png"};
    f.dnd.data = "https://example.com/cat\r\n";
    f.drop_at(at);
    CHECK(f.dnd.finished == 1);
    CHECK(f.dnd.received.empty());
    CHECK(f.browser.status_bar().message() == "Only files can be dropped");
    CHECK(listing(f.trash).empty());
}

TEST_CASE("drop: onto a step of the breadcrumb and a place of the sidebar; the trash trashes") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    // The breadcrumb's step for root.
    std::optional<std::pair<float, float>> crumb;
    for (float x = 200.0F; x < kWidth && !crumb; x += 4.0F) {
        if (f.browser.breadcrumb().path_at(x, 20.0F) == f.root) {
            crumb = std::pair{x, 20.0F};
        }
    }
    REQUIRE(crumb);
    f.drag(f.photos, "P2.ORF");
    f.drop_at(crumb.value_or(std::pair{0.0F, 0.0F}));
    CHECK(listing(f.root) == Names{"P2.ORF", "album", "photos", "sub"});

    // The sidebar's places: Album, then the trash.
    const auto place = [&f](const fs::path& path) {
        for (float y = 0.0F; y < kHeight; y += 3.0F) {
            if (const nordend::fs::Place* found = f.browser.sidebar().place_under(40.0F, y);
                found != nullptr && found->path == path) {
                return std::pair{40.0F, y};
            }
        }
        FAIL("no place for " << path);
        return std::pair{0.0F, 0.0F};
    };
    f.drag(f.photos, "P1.ORF");
    f.drop_at(place(f.album));
    CHECK(listing(f.album) == Names{"P1.ORF", "P1.ORF.xmp"});

    f.show(f.root, Browser::Mode::details);
    f.drag(f.root, "P2.ORF");
    f.drop_at(place(nordend::fs::trash_path()));
    CHECK(listing(f.trash / "files") == Names{"P2.ORF"});
}

TEST_CASE("drop: nothing goes onto the breadcrumb's steps inside an archive") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    nordend::fs::forget_archive_trees();
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.root / "basic.zip");
    f.show(f.root / "basic.zip" / "docs", Browser::Mode::details);
    REQUIRE(f.browser.breadcrumb().archive() == f.root / "basic.zip");
    const std::vector<std::string> shown = f.browser.breadcrumb().shown();
    REQUIRE(shown.size() >= 2);
    CHECK(shown[shown.size() - 2] == "basic.zip");
    CHECK(shown.back() == "docs");
    // root takes files; the archive's step and docs, inside it, do not.
    bool root = false;
    for (float x = 0.0F; x < kWidth; x += 2.0F) {
        const std::optional<fs::path> path = f.browser.breadcrumb().path_at(x, 20.0F);
        root = root || path == f.root;
        CHECK_FALSE((path && path->string().starts_with((f.root / "basic.zip").string())));
    }
    CHECK(root);

    // Out of it: no archive, no mark.
    f.show(f.root, Browser::Mode::details);
    CHECK(f.browser.breadcrumb().archive().empty());
}

TEST_CASE("sidebar bookmarks: Ctrl+D and the menus add folders once; removed again") {
    Fixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.key(key(XKB_KEY_d, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(nordend::core::read_text_file(f.bookmarks).text ==
          nordend::core::file_uri(f.root) + "\n");
    CHECK(f.browser.status_bar().message() == "“root” added to the sidebar");
    CHECK(f.reloads == 1);
    CHECK(f.browser.sidebar().places().back().path == f.root);

    CHECK(f.browser.key(key(XKB_KEY_d, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.status_bar().message() == "Already in the sidebar");
    CHECK(f.reloads == 1);

    // "Add to Sidebar" on two folders selected; files have none.
    const auto run_item = [&f](const std::string& id) {
        const auto& items = f.browser.context_menu().items();
        const auto item = std::ranges::find(items, id, &nordend::views::MenuItem::id);
        REQUIRE(item != items.end());
        const std::function<void()> action = item->action;
        f.browser.context_menu().close();
        action();
        REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    };
    std::shared_ptr<nordend::views::Folder> shown = f.browser.details().folder();
    shown->select_name("album");
    shown->set_cursor(1, nordend::views::SelectMode::toggle);  // album, photos, sub
    REQUIRE(shown->selected_names() == Names{"album", "photos"});
    f.browser.open_menu_from_keyboard();
    run_item("add_bookmark");
    CHECK(f.browser.status_bar().message() == "2 folders added to the sidebar");

    f.browser.remove_from_sidebar(f.album);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.status_bar().message() == "“album” removed from the sidebar");
    CHECK(nordend::fs::parse_bookmarks(nordend::core::read_text_file(f.bookmarks).text).size() ==
          2);

    // The folder's own menu, from its empty part.
    f.browser.open(f.album);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    f.browser.open_menu(500.0F, 500.0F, false);
    run_item("add_bookmark");
    CHECK(f.browser.status_bar().message() == "“album” added to the sidebar");

    // A file where the file should be: a message, nothing else.
    f.browser.set_bookmarks_file(f.root);
    f.browser.add_to_sidebar({f.photos});
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.status_bar().message().starts_with("The sidebar could not be changed: "));
}

TEST_CASE("sidebar bookmarks: folders dropped below the places are added; files are not") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::details);
    const std::pair<float, float> below{60.0F, 600.0F};  // the sidebar, under its last place
    REQUIRE(f.browser.sidebar().in_bookmark_zone(below.first, below.second));

    f.drag(f.photos.parent_path(), "photos");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = below.first, .y = below.second});
    CHECK(f.dnd.accepted);
    f.drop_at(below);
    CHECK(f.browser.status_bar().message() == "“photos” added to the sidebar");
    CHECK(listing(f.root) == Names{"album", "photos", "sub"});  // nothing moved
    // Now there is a "BOOKMARKS" title above the bookmark: it takes them too.
    bool title = false;
    for (float y = 0.0F; y < 400.0F && !title; y += 3.0F) {
        title = f.browser.sidebar().in_bookmark_zone(60.0F, y) &&
                f.browser.sidebar().place_under(60.0F, y) == nullptr;
    }
    CHECK(title);

    // A file is no bookmark.
    f.show(f.photos, Browser::Mode::details);
    f.drag(f.photos, "P2.ORF");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = below.first, .y = below.second});
    CHECK_FALSE(f.dnd.accepted);  // a file
    f.drop_at(below);
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});

    // Right click on the bookmark: its menu removes it.
    for (float y = 0.0F; y < kHeight; y += 3.0F) {
        const nordend::fs::Place* place = f.browser.sidebar().place_under(40.0F, y);
        if (place != nullptr && place->section == nordend::fs::Place::Section::bookmarks) {
            f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = 40.0F, .y = y},
                              Browser::Clock::now());
            f.browser.pointer({.kind = PointerEvent::Kind::press,
                               .x = 40.0F,
                               .y = y,
                               .button = PointerButton::right,
                               .click_count = 1},
                              Browser::Clock::now());
            break;
        }
    }
    REQUIRE(f.browser.context_menu().is_open());
    // No folder chooser set: no "Choose Folder…". The only bookmark is first and last.
    const auto& items = f.browser.context_menu().items();
    REQUIRE(items.size() == 4);
    CHECK(items[0].id == "rename_bookmark");
    CHECK(items[1].id == "move_bookmark_up");
    CHECK_FALSE(items[1].enabled);
    CHECK(items[2].id == "move_bookmark_down");
    CHECK_FALSE(items[2].enabled);
    CHECK(items[3].id == "remove_bookmark");

    // With a folder chooser: "Choose Folder…" starts it in the bookmark's folder, and the folder
    // chosen replaces it.
    f.browser.context_menu().close();
    std::optional<fs::path> asked;
    f.browser.set_folder_chooser(
        [&](const fs::path& start, const std::function<void(fs::path)>& chosen) {
            asked = start;
            chosen(f.album);
        });
    const nordend::fs::Place* bookmark = nullptr;
    float bookmark_y = 0.0F;
    for (float y = 0.0F; y < kHeight && bookmark == nullptr; y += 3.0F) {
        const nordend::fs::Place* place = f.browser.sidebar().place_under(40.0F, y);
        if (place != nullptr && place->section == nordend::fs::Place::Section::bookmarks) {
            bookmark = place;
            bookmark_y = y;
        }
    }
    REQUIRE(bookmark != nullptr);
    const fs::path was = bookmark->path;
    f.browser.pointer({.kind = PointerEvent::Kind::press,
                       .x = 40.0F,
                       .y = bookmark_y,
                       .button = PointerButton::right,
                       .click_count = 1},
                      Browser::Clock::now());
    REQUIRE(f.browser.context_menu().is_open());
    const auto& with_chooser = f.browser.context_menu().items();
    REQUIRE(with_chooser.size() == 5);
    REQUIRE(with_chooser[1].id == "choose_bookmark_folder");
    const std::function<void()> choose = with_chooser[1].action;
    f.browser.context_menu().close();
    choose();
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    CHECK(asked == was);
    CHECK(nordend::core::read_text_file(f.bookmarks).text ==
          nordend::core::file_uri(f.album) + "\n");
}

TEST_CASE("sidebar bookmarks: renamed with F2, moved with Alt+arrows, pointed elsewhere") {
    Fixture f;
    f.browser.open(f.root);
    f.browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    f.browser.add_to_sidebar({f.root, f.photos});
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    const auto bookmarks = [&f] { return nordend::core::read_text_file(f.bookmarks).text; };
    const auto settle = [&f] { REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); })); };
    const std::string root_line = nordend::core::file_uri(f.root);
    const std::string photos_line = nordend::core::file_uri(f.photos);
    REQUIRE(bookmarks() == root_line + "\n" + photos_line + "\n");

    // Into the sidebar, onto the photos' bookmark; F2 opens the field, Enter confirms.
    CHECK(f.browser.key(key(XKB_KEY_F6), Browser::Clock::now()));
    REQUIRE(f.browser.sidebar().focused());
    f.browser.sidebar().set_cursor_to(f.photos);
    CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    REQUIRE(f.browser.sidebar().renaming());
    CHECK_FALSE(f.browser.name_editor().active());  // the view's rename did not start
    f.browser.sidebar().paste("Pictures");          // over the label, all selected
    CHECK(f.browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
    CHECK_FALSE(f.browser.sidebar().renaming());
    settle();
    CHECK(bookmarks() == root_line + "\n" + photos_line + " Pictures\n");
    CHECK(f.browser.status_bar().message() == "Renamed “Pictures” in the sidebar");

    // Escape leaves the label as it was; nothing is written.
    const int reloads = f.reloads;
    CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    f.browser.sidebar().paste("Something else");
    CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
    settle();
    CHECK_FALSE(f.browser.sidebar().renaming());
    CHECK(f.browser.sidebar().focused());
    CHECK(f.reloads == reloads);

    // Alt+Up moves it above the root's; the cursor follows it; first already: nothing more.
    CHECK(f.browser.key(key(XKB_KEY_Up, {.alt = true}), Browser::Clock::now()));
    settle();
    CHECK(bookmarks() == photos_line + " Pictures\n" + root_line + "\n");
    const auto cursor_path = [&f] {
        const auto& places = f.browser.sidebar().places();
        const std::optional<std::size_t> at = f.browser.sidebar().cursor();
        return at && *at < places.size() ? places[*at].path : fs::path{};
    };
    CHECK(cursor_path() == f.photos);
    CHECK(f.browser.key(key(XKB_KEY_Up, {.alt = true}), Browser::Clock::now()));
    settle();
    CHECK(bookmarks() == photos_line + " Pictures\n" + root_line + "\n");
    CHECK(f.browser.key(key(XKB_KEY_Down, {.alt = true}), Browser::Clock::now()));
    settle();
    CHECK(bookmarks() == root_line + "\n" + photos_line + " Pictures\n");

    // Off a bookmark (the Album place): F2 and Alt+Up are the sidebar's, and do nothing.
    f.browser.sidebar().set_cursor_to(f.album);
    CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    CHECK_FALSE(f.browser.sidebar().renaming());
    CHECK_FALSE(f.browser.name_editor().active());
    CHECK(f.browser.key(key(XKB_KEY_Up, {.alt = true}), Browser::Clock::now()));
    settle();
    CHECK(bookmarks() == root_line + "\n" + photos_line + " Pictures\n");

    // Pointed to the album: same label, same place; the cursor goes with it.
    f.browser.sidebar().set_cursor_to(f.photos);
    f.browser.repoint_bookmark(f.photos, f.album);
    settle();
    CHECK(bookmarks() == root_line + "\n" + nordend::core::file_uri(f.album) + " Pictures\n");
    CHECK(f.browser.status_bar().message() == "The bookmark now opens “album”");
    // To a folder with a bookmark already, or to a file: refused.
    f.browser.repoint_bookmark(f.album, f.root);
    settle();
    CHECK(f.browser.status_bar().message() == "Already in the sidebar");
    f.browser.repoint_bookmark(f.album, f.photos / "P1.ORF");
    settle();
    CHECK(f.browser.status_bar().message() == "Only folders go in the sidebar");
    CHECK(bookmarks() == root_line + "\n" + nordend::core::file_uri(f.album) + " Pictures\n");

    // An empty label gives the folder's own name back.
    f.browser.rename_bookmark(f.album, "");
    settle();
    CHECK(bookmarks() == root_line + "\n" + nordend::core::file_uri(f.album) + "\n");
}

TEST_CASE("sidebar bookmarks: cursor follows repointed bookmark once async places arrive") {
    Fixture f;
    const fs::path other = f.root / "other";
    fs::create_directories(other);

    // Replace Fixture's synchronous reload with an asynchronous one: set_places() arrives later.
    int reload_requests = 0;
    f.browser.set_places_reload([&] { ++reload_requests; });

    const auto read_places = [&]() {
        std::vector<nordend::fs::Place> places{
            {.section = nordend::fs::Place::Section::places,
             .label = "Album",
             .path = f.album,
             .icon = "folder",
             .disk = {}},
            {.section = nordend::fs::Place::Section::places,
             .label = "Trash",
             .path = nordend::fs::trash_path(),
             .icon = "trash",
             .disk = {}},
        };
        for (nordend::fs::Place& place :
             nordend::fs::parse_bookmarks(nordend::core::read_text_file(f.bookmarks).text)) {
            places.push_back(std::move(place));
        }
        return places;
    };
    const auto settle = [&] { REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); })); };
    const auto cursor_place = [&]() -> std::optional<nordend::fs::Place> {
        const std::optional<std::size_t> cursor = f.browser.sidebar().cursor();
        if (!cursor || *cursor >= f.browser.sidebar().places().size()) {
            return std::nullopt;
        }
        return f.browser.sidebar().places()[*cursor];
    };

    f.browser.open(f.root);
    settle();
    f.browser.add_to_sidebar({f.root, f.photos});
    settle();
    REQUIRE(reload_requests == 1);
    const std::vector<nordend::fs::Place> initial = read_places();
    f.browser.set_places(initial);

    // Focus the sidebar and place the cursor on the photos bookmark.
    f.browser.sidebar().set_focused(true);
    f.browser.sidebar().set_cursor_to(f.photos);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->section == nordend::fs::Place::Section::bookmarks);
    CHECK(cursor_place()->path == f.photos);

    // Repoint photos -> album: bookmarks file updates, reload is queued asynchronously.
    f.browser.repoint_bookmark(f.photos, f.album);
    settle();
    REQUIRE(reload_requests == 2);

    // An identical set_places() before the new list arrives does not consume the pending follow.
    f.browser.set_places(initial);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->path == f.photos);

    // When the new list arrives, the cursor moves to the repointed bookmark (not the Album place).
    const std::vector<nordend::fs::Place> after_album = read_places();
    f.browser.set_places(after_album);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->section == nordend::fs::Place::Section::bookmarks);
    CHECK(cursor_place()->path == f.album);

    // The follow is one-shot: moving away and receiving another new list leaves the cursor alone.
    f.browser.sidebar().set_cursor_to(f.root);
    std::vector<nordend::fs::Place> with_extra = after_album;
    with_extra.push_back({.section = nordend::fs::Place::Section::bookmarks,
                          .label = "other",
                          .path = other,
                          .icon = "folder",
                          .disk = {}});
    f.browser.set_places(with_extra);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->path == f.root);

    // If the user moves the cursor before async set_places() arrives, do not overwrite it.
    f.browser.set_places(after_album);
    f.browser.sidebar().set_cursor_to(after_album.back());  // album bookmark
    f.browser.repoint_bookmark(f.album, f.photos);
    settle();
    REQUIRE(reload_requests == 3);
    CHECK(f.browser.sidebar().key(key(XKB_KEY_Up)));  // user moves cursor to root bookmark
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->path == f.root);
    const std::vector<nordend::fs::Place> after_photos = read_places();
    f.browser.set_places(after_photos);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->path == f.root);

    // If the repointed bookmark is absent from the next new list, do nothing and consume one-shot.
    f.browser.sidebar().set_cursor_to(f.photos);
    f.browser.repoint_bookmark(f.photos, f.album);
    settle();
    REQUIRE(reload_requests == 4);
    std::vector<nordend::fs::Place> without_album = after_photos;
    std::erase_if(without_album, [&](const nordend::fs::Place& place) {
        return place.section == nordend::fs::Place::Section::bookmarks && place.path == f.photos;
    });
    f.browser.set_places(without_album);
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->section == nordend::fs::Place::Section::places);
    // Even if a later list contains the bookmark, the one-shot follow has already been spent.
    f.browser.set_places(read_places());
    REQUIRE(cursor_place().has_value());
    CHECK(cursor_place()->section == nordend::fs::Place::Section::places);
}

TEST_CASE("sidebar bookmarks: Ctrl+C and Ctrl+X in the label's field copy and cut it as text") {
    Fixture f;
    std::vector<nordend::views::SystemClipboard::Format> offered;
    nordend::views::SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
        offered = std::move(formats);
    };
    f.browser.set_system_clipboard(std::move(clipboard));
    f.browser.open(f.root);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    f.browser.add_to_sidebar({f.root, f.photos});
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    const std::string before = nordend::core::read_text_file(f.bookmarks).text;
    CHECK(f.browser.key(key(XKB_KEY_F6), Browser::Clock::now()));
    f.browser.sidebar().set_cursor_to(f.photos);
    CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    REQUIRE(f.browser.sidebar().renaming());
    const nordend::ui::TextField& field = f.browser.sidebar().field();
    const std::string label = field.text();  // all selected
    REQUIRE_FALSE(label.empty());

    CHECK(f.browser.key(key(XKB_KEY_c, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front() ==
          nordend::views::SystemClipboard::Format{"text/plain;charset=utf-8", label});
    CHECK(field.text() == label);
    offered.clear();
    CHECK(f.browser.key(key(XKB_KEY_x, {.ctrl = true}), Browser::Clock::now()));
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front().second == label);
    CHECK(field.text().empty());
    CHECK(f.browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now()));
    CHECK(field.text() == label);

    CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK_FALSE(f.browser.sidebar().renaming());
    CHECK(nordend::core::read_text_file(f.bookmarks).text == before);
}

TEST_CASE("sidebar disks: a click on the eject icon ejects; the right click offers the rest") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    std::vector<std::string> calls;
    f.browser.set_devices({
        .mount =
            [&calls](const std::string& volume, const nordend::views::Devices::Mounted& /*done*/) {
                calls.push_back("mount " + volume);
            },
        .unmount =
            [&calls](const std::string& volume, const nordend::views::Devices::Done& /*done*/) {
                calls.push_back("unmount " + volume);
            },
        .eject =
            [&calls](const std::string& volume, const nordend::views::Devices::Done& /*done*/) {
                calls.push_back("eject " + volume);
            },
        .mount_image = {},
    });
    std::vector<nordend::fs::Place> places = f.browser.sidebar().places();
    places.push_back({.section = nordend::fs::Place::Section::drives,
                      .label = "kinetic",
                      .path = f.album,
                      .icon = "usb",
                      .disk = {.volume = "sdb1", .mounted = true, .ejectable = true}});
    places.push_back({.section = nordend::fs::Place::Section::drives,
                      .label = "spare",
                      .path = {},
                      .icon = "database-off",
                      .disk = {.volume = "sdc1", .mounted = false, .ejectable = false}});
    f.browser.set_places(places);
    f.show(f.root, Browser::Mode::details);

    const std::optional<nordend::ui::Rect> eject = f.browser.sidebar().eject_icon(f.album);
    REQUIRE(eject);
    const nordend::ui::Rect icon = eject.value_or(nordend::ui::Rect{});
    const auto click = [&f](float x, float y, PointerButton button) {
        f.browser.pointer({.kind = PointerEvent::Kind::motion, .x = x, .y = y},
                          Browser::Clock::now());
        f.browser.pointer(
            {.kind = PointerEvent::Kind::press, .x = x, .y = y, .button = button, .click_count = 1},
            Browser::Clock::now());
        f.browser.pointer({.kind = PointerEvent::Kind::release, .x = x, .y = y, .button = button},
                          Browser::Clock::now());
    };
    click(icon.x + (icon.width / 2.0F), icon.y + (icon.height / 2.0F), PointerButton::left);
    CHECK(calls == std::vector<std::string>{"eject sdb1"});

    // The disk not mounted: a click mounts it; its menu can only mount it.
    float spare = -1.0F;
    for (float y = 0.0F; y < kHeight && spare < 0.0F; y += 3.0F) {
        const nordend::fs::Place* const place = f.browser.sidebar().place_under(40.0F, y);
        if (place != nullptr && place->label == "spare") {
            spare = y;
        }
    }
    REQUIRE(spare >= 0.0F);
    click(40.0F, spare, PointerButton::left);
    CHECK(calls.back() == "mount sdc1");
    click(40.0F, spare, PointerButton::right);
    REQUIRE(f.browser.context_menu().is_open());
    const auto& items = f.browser.context_menu().items();
    REQUIRE(items.size() == 2);
    CHECK(items[0].id == "mount");
    CHECK(items[0].enabled);
    CHECK(items[1].id == "unmount");
    CHECK_FALSE(items[1].enabled);
    f.browser.context_menu().close();

    // Nothing can be dropped onto a disk not mounted.
    f.drag(f.root, "sub");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = 40.0F, .y = spare});
    CHECK_FALSE(f.dnd.accepted);
}

TEST_CASE("band: from empty space, or beside a name, selects what it touches; Ctrl adds") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::details, Browser::Mode::grid}) {
        CAPTURE(static_cast<int>(mode));
        f.show(f.photos, mode);
        // From empty space to P1.ORF.xmp: in the lists up from below the entries (that one and
        // the one after it), in the grid down from the margin above the cells (that one).
        const auto empty = f.point_of(f.photos, "");
        const auto xmp = f.point_of(f.photos, "P1.ORF.xmp");
        f.band(empty, xmp);
        CHECK(f.selected(f.photos) ==
              (mode == Browser::Mode::grid ? Names{"P1.ORF.xmp"} : Names{"P1.ORF.xmp", "P2.ORF"}));
        f.pointer(PointerEvent::Kind::release, xmp);
        CHECK_FALSE(f.browser.banding());
        f.draw();

        // Beside P1.ORF's name down to P2.ORF: all three, and nothing dragged.
        f.band(f.beside(f.photos, "P1.ORF"), f.point_of(f.photos, "P2.ORF"));
        CHECK(f.selected(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
        f.pointer(PointerEvent::Kind::release, f.point_of(f.photos, "P2.ORF"));
        CHECK(f.dnd.started.empty());
        f.draw();

        // A click on P1.ORF, then a band with Ctrl over P2.ORF alone: both.
        const auto first = f.point_of(f.photos, "P1.ORF");
        f.pointer(PointerEvent::Kind::press, first);
        f.pointer(PointerEvent::Kind::release, first);
        f.draw();
        REQUIRE(f.selected(f.photos) == Names{"P1.ORF"});
        const auto last = f.beside(f.photos, "P2.ORF");
        f.band(last, {last.first + 1.0F, last.second + 7.0F}, {.ctrl = true});
        CHECK(f.selected(f.photos) == Names{"P1.ORF", "P2.ORF"});
        f.pointer(PointerEvent::Kind::release, last);
        f.draw();

        // A click beside a name, without moving, selects that entry as before.
        const auto beside = f.beside(f.photos, "P2.ORF");
        f.pointer(PointerEvent::Kind::press, beside);
        f.pointer(PointerEvent::Kind::release, beside);
        CHECK(f.selected(f.photos) == Names{"P2.ORF"});
        CHECK_FALSE(f.browser.banding());
    }
}

TEST_CASE("band: from empty space, the cursor ends on the entry touched nearest the pointer") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::details, Browser::Mode::grid}) {
        CAPTURE(static_cast<int>(mode));
        f.show(f.photos, mode);
        // Up from below the lists' entries, down from above the grid's cells: P1.ORF.xmp is the
        // nearest either way.
        const auto xmp = f.point_of(f.photos, "P1.ORF.xmp");
        f.band(f.point_of(f.photos, ""), xmp);
        std::shared_ptr<nordend::views::Folder> folder = f.browser.columns().focused_folder();
        if (mode == Browser::Mode::grid) {
            folder = f.browser.grid().folder();
        } else if (mode == Browser::Mode::details) {
            folder = f.browser.details().folder();
        }
        REQUIRE(folder);
        REQUIRE(folder->path() == f.photos);
        CHECK(folder->cursor_entry() == nullptr);  // not while the band grows
        f.pointer(PointerEvent::Kind::release, xmp);
        REQUIRE(folder->cursor_entry() != nullptr);
        CHECK(folder->cursor_entry()->name == "P1.ORF.xmp");
        f.draw();
        if (mode == Browser::Mode::details) {
            // Shift+click goes on from the band's other end, P2.ORF.
            const auto first = f.point_of(f.photos, "P1.ORF");
            f.pointer(PointerEvent::Kind::press, first, 1, {.shift = true});
            f.pointer(PointerEvent::Kind::release, first, 1, {.shift = true});
            CHECK(f.selected(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
            f.draw();

            // Escape while the band is held: what it chose stays, and no cursor comes.
            f.band(f.point_of(f.photos, ""), xmp);
            CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
            f.pointer(PointerEvent::Kind::release, xmp);
            CHECK(folder->cursor_entry() == nullptr);
            CHECK(folder->selected_count() == 0);
            f.draw();

            // A band that ends without the button coming up (the pointer leaves) leaves no cursor:
            // the press on empty space took it.
            f.band(f.point_of(f.photos, ""), xmp);
            f.pointer(PointerEvent::Kind::leave, xmp);
            CHECK_FALSE(f.browser.banding());
            CHECK(folder->cursor_entry() == nullptr);
            f.draw();
        }
        if (mode == Browser::Mode::grid) {
            // F2 edits it, the selection as it was.
            REQUIRE(f.selected(f.photos) == Names{"P1.ORF.xmp"});
            CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
            REQUIRE(f.browser.name_editor().active());
            CHECK(f.browser.name_editor().field().text() == "P1.ORF.xmp");
            CHECK(f.selected(f.photos) == Names{"P1.ORF.xmp"});
        }
    }
}

TEST_CASE("band: in the grid, the cursor goes to the corner the band ended at") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    const fs::path many = f.root / "many";
    fs::create_directories(many);
    for (int i = 0; i < 40; ++i) {
        std::ofstream{many / std::format("photo-{:02}.jpg", i)} << i;
    }
    f.show(many, Browser::Mode::grid);
    const std::shared_ptr<nordend::views::Folder> folder = f.browser.grid().folder();
    const std::size_t columns = f.browser.grid().columns();
    REQUIRE(columns > 1);
    REQUIRE((3 * columns) + 2 <= 40);
    const auto name = [](std::size_t i) { return std::format("photo-{:02}.jpg", i); };
    // From the top row's last cell down and to the left, onto the third row's first.
    const auto from = f.beside(many, name(columns - 1));
    const auto to = f.point_of(many, name(2 * columns));
    f.band(from, to);
    f.pointer(PointerEvent::Kind::release, to);
    CHECK(folder->selected_count() == 3 * columns);
    REQUIRE(folder->cursor_entry() != nullptr);
    CHECK(folder->cursor_entry()->name == name(2 * columns));
    f.draw();

    // Shift+click goes on from the top right corner.
    const auto last = f.point_of(many, name((3 * columns) + 1));
    f.pointer(PointerEvent::Kind::press, last, 1, {.shift = true});
    f.pointer(PointerEvent::Kind::release, last, 1, {.shift = true});
    CHECK(folder->selected_count() == (3 * columns) + 1 - (columns - 1) + 1);
}

TEST_CASE("band: beyond the bottom of the list, it scrolls and selects as it goes") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    const fs::path many = f.root / "many";
    fs::create_directories(many);
    for (int i = 0; i < 80; ++i) {
        std::ofstream{many / std::format("photo-{:02}.jpg", i)} << i;
    }
    f.show(many, Browser::Mode::details);
    const std::shared_ptr<nordend::views::Folder> folder = f.browser.details().folder();
    const auto start = f.beside(many, "photo-00.jpg");
    f.band(start, {start.first, static_cast<float>(kHeight) - 2.0F});
    // The rows shown are selected at once; the rest come while the list scrolls.
    const std::size_t shown = folder->selected_count();
    CHECK(shown > 5);
    CHECK(shown < 80);
    CHECK(run_until(f.loop, [&] {
        f.draw();
        return folder->selected_count() == 80;
    }));
    f.pointer(PointerEvent::Kind::release, {start.first, static_cast<float>(kHeight) - 2.0F});
    CHECK_FALSE(f.browser.banding());
    CHECK(folder->selected_count() == 80);
}

TEST_CASE("sidebar bookmarks: the label's field selects with a drag and a double click") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    f.browser.open(f.root);
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    f.browser.add_to_sidebar({f.root, f.photos});
    REQUIRE(run_until(f.loop, [&] { return !f.browser.loading(); }));
    CHECK(f.browser.key(key(XKB_KEY_F6), Browser::Clock::now()));
    f.browser.sidebar().set_cursor_to(f.photos);
    CHECK(f.browser.key(key(XKB_KEY_F2), Browser::Clock::now()));
    REQUIRE(f.browser.sidebar().renaming());
    f.draw();
    const nordend::ui::TextField& field = f.browser.sidebar().field();
    const nordend::ui::Rect box = field.bounds();
    REQUIRE_FALSE(box.empty());
    const float y = box.y + (box.height / 2.0F);
    const std::pair<std::size_t, std::size_t> all{0, field.text().size()};

    // From the end of the label past its start: all of it.
    f.pointer(PointerEvent::Kind::press, {box.right() - 1.0F, y});
    CHECK(field.selection().first == field.selection().second);
    f.pointer(PointerEvent::Kind::motion, {box.x - 30.0F, y});
    f.pointer(PointerEvent::Kind::release, {box.x - 30.0F, y});
    CHECK(field.selection() == all);
    CHECK(f.browser.sidebar().renaming());

    // A click, then a double click.
    f.pointer(PointerEvent::Kind::press, {box.right() - 1.0F, y});
    f.pointer(PointerEvent::Kind::release, {box.right() - 1.0F, y});
    CHECK(field.selection().first == field.selection().second);
    f.pointer(PointerEvent::Kind::press, {box.right() - 1.0F, y}, 2);
    f.pointer(PointerEvent::Kind::release, {box.right() - 1.0F, y}, 2);
    CHECK(field.selection() == all);
    CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
}

TEST_CASE("sidebar tree: the chevron unfolds, a name opens, F6 lands on it; no drops there") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    fs::create_directories(f.album / "2026" / "june");
    f.browser.set_sidebar_tree(true);
    f.show(f.root, Browser::Mode::grid);
    float album_y = -1.0F;
    for (float y = 0.0F; y < kHeight && album_y < 0.0F; y += 3.0F) {
        if (const nordend::fs::Place* found = f.browser.sidebar().place_under(100.0F, y);
            found != nullptr && found->path == f.album) {
            album_y = y + 6.0F;
        }
    }
    REQUIRE(album_y >= 0.0F);
    nordend::views::FolderTree& tree = *f.browser.sidebar().tree();
    const auto click = [&f](float x, float y) {
        f.pointer(PointerEvent::Kind::motion, {x, y});
        f.pointer(PointerEvent::Kind::press, {x, y});
        f.pointer(PointerEvent::Kind::release, {x, y});
    };

    click(14.0F, album_y);  // its chevron
    REQUIRE(run_until(f.loop, [&] { return !tree.busy(); }));
    f.draw();
    CHECK(tree.fold_of(f.album, f.album, false) == nordend::views::FolderTree::Fold::unfolded);
    CHECK(f.browser.grid().folder()->path() == f.root);  // nothing opened
    const float year_y = album_y + nordend::views::Sidebar::kRowHeight;
    CHECK(f.browser.sidebar().place_under(100.0F, year_y) == nullptr);  // a folder, no place
    CHECK_FALSE(f.browser.sidebar().in_bookmark_zone(100.0F, year_y));

    // A drop onto it does nothing.
    f.show(f.photos, Browser::Mode::grid);
    f.drag(f.photos, "P2.ORF");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = 100.0F, .y = year_y});
    f.browser.drop_event({.kind = DropEvent::Kind::motion, .x = 100.0F, .y = year_y});
    CHECK_FALSE(f.dnd.accepted);
    f.drop_at({100.0F, year_y});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
    CHECK(listing(f.album / "2026") == Names{"june"});

    // A click on its name opens it, and its row is the current one.
    click(100.0F, year_y);
    REQUIRE(f.settle());
    CHECK(f.browser.grid().folder()->path() == f.album / "2026");
    CHECK(f.browser.sidebar().current_folder() == f.album / "2026");
    f.browser.key(key(XKB_KEY_F6), Browser::Clock::now());
    CHECK(f.browser.sidebar().cursor() == 0U);
    CHECK(f.browser.sidebar().cursor_folder() == f.album / "2026");
    f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now());

    // Folded again, the place's row is the current one.
    click(14.0F, album_y);
    f.draw();
    CHECK(tree.levels() == 0);
    CHECK(f.browser.sidebar().current_folder().empty());
}

TEST_CASE("drop: a move is never finished as moved, and bookmarks offer copy only") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    const fs::path outside = f.dir.path / "outside";
    fs::create_directories(outside / "folder");
    std::ofstream{outside / "note.txt"} << "note";
    f.show(f.root, Browser::Mode::details);

    const std::pair<float, float> below{60.0F, 600.0F};
    REQUIRE(f.browser.sidebar().in_bookmark_zone(below.first, below.second));

    // Over the bookmarks zone: offer copy only so the source never deletes a bookmarked folder.
    f.dnd.types = {"text/uri-list"};
    f.dnd.source_actions = nordend::ui::kDndCopy | nordend::ui::kDndMove;
    f.dnd.action = nordend::ui::kDndMove;
    f.dnd.data = nordend::views::uri_list(std::vector<fs::path>{outside / "folder"});
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = below.first, .y = below.second});
    CHECK(f.dnd.accepted == std::optional<std::string>{"text/uri-list"});
    CHECK(f.dnd.accepted_actions == nordend::ui::kDndCopy);
    f.drop_at(below);
    REQUIRE(run_until(f.loop, [&f] { return !f.dnd.taken.empty() && !f.browser.loading(); }));
    CHECK_FALSE(f.dnd.taken.back());
    CHECK(fs::is_directory(outside / "folder"));

    // Into a folder with Move: Nordend moves the file itself, so finish reports false.
    const auto album = f.point_of(f.root, "album");
    f.dnd.action = nordend::ui::kDndMove;
    f.dnd.data = nordend::views::uri_list(std::vector<fs::path>{outside / "note.txt"});
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = album.first, .y = album.second});
    CHECK(f.dnd.accepted_actions == (nordend::ui::kDndCopy | nordend::ui::kDndMove));
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] {
        return f.dnd.taken.size() == 2 && !f.browser.loading() &&
               f.browser.transfers_pending() == 0;
    }));
    CHECK_FALSE(f.dnd.taken.back());
    CHECK(listing(f.album) == Names{"note.txt"});

    // A regular copy drop still finishes as taken.
    std::ofstream{outside / "copy.txt"} << "copy";
    f.dnd.action = nordend::ui::kDndCopy;
    f.dnd.data = nordend::views::uri_list(std::vector<fs::path>{outside / "copy.txt"});
    f.drop_at(album);
    REQUIRE(run_until(f.loop, [&f] {
        return f.dnd.taken.size() == 3 && !f.browser.loading() &&
               f.browser.transfers_pending() == 0;
    }));
    CHECK(f.dnd.taken.back());
    CHECK(listing(f.album) == Names{"copy.txt", "note.txt"});
}

namespace {

using Point = std::pair<float, float>;

// A drag held over things that open. The times are short; what they do is the same.
struct HoverFixture : Fixture {
    static constexpr std::chrono::milliseconds kRest{60};
    static constexpr std::chrono::milliseconds kSettle{80};

    HoverFixture() {
        browser.set_drag_times({.rest = kRest, .settle = kSettle});
        browser.set_open_on_drag(true);
        fs::create_directories(album / "deep" / "deeper");
        fs::create_directories(album / "other");
    }

    void move(Point at) {
        browser.drop_event({.kind = DropEvent::Kind::motion, .x = at.first, .y = at.second});
    }

    void drop(Point at) {
        browser.drop_event({.kind = DropEvent::Kind::drop, .x = at.first, .y = at.second});
        browser.drag_ended(true);
        REQUIRE(settle());
    }

    void wait(std::chrono::milliseconds time) {
        const auto until = Browser::Clock::now() + time;
        run_until(loop, [&] { return Browser::Clock::now() >= until; });
    }

    [[nodiscard]] fs::path shown() {
        return browser.mode() == Browser::Mode::grid ? browser.grid().folder()->path()
               : browser.mode() == Browser::Mode::details
                   ? browser.details().folder()->path()
                   : browser.columns().focused_folder()->path();
    }

    // Rests on a point until folder is shown; not drawn since.
    void rest(Point at, const fs::path& folder) {
        move(at);
        REQUIRE(run_until(loop, [&] { return shown() == folder; }));
    }

    // Loaded and drawn at rest.
    void arrive() {
        REQUIRE(run_until(loop, [this] {
            draw();
            return !browser.loading() && !browser.animating();
        }));
        draw();
    }

    // The pointer is let settle in what opened, then the ordinary targets are back.
    void land(Point from) {
        arrive();
        wait(kSettle + 20ms);
        move({from.first + 30.0F, from.second});
    }

    void drag_foreign(const fs::path& file) {
        dnd.types = {"text/uri-list"};
        dnd.source_actions = nordend::ui::kDndCopy;
        dnd.action = nordend::ui::kDndCopy;
        dnd.data = "file://" + file.string() + "\r\n";
    }

    [[nodiscard]] Point crumb(const fs::path& folder) {
        for (float y = 0.0F; y < 90.0F; y += 4.0F) {
            for (float x = 0.0F; x < kWidth; x += 4.0F) {
                if (browser.breadcrumb().path_at(x, y) == folder) {
                    return {x + 4.0F, y + 2.0F};
                }
            }
        }
        FAIL("no step for " << folder);
        return {};
    }

    [[nodiscard]] Point place(const fs::path& path) {
        for (float y = 0.0F; y < kHeight; y += 3.0F) {
            if (const nordend::fs::Place* found = browser.sidebar().place_under(40.0F, y);
                found != nullptr && found->path == path) {
                return {40.0F, y + 6.0F};
            }
        }
        FAIL("no place for " << path);
        return {};
    }
};

constexpr std::array kModes{Browser::Mode::details, Browser::Mode::grid, Browser::Mode::columns};

}  // namespace

TEST_CASE("open on drag: a drop as the folder opens, loads or has just come goes into it") {
    for (const Browser::Mode mode : kModes) {
        CAPTURE(static_cast<int>(mode));
        for (const int moment : {0, 1, 2, 3, 4}) {
            CAPTURE(moment);
            HoverFixture f;
            if (!f.gl) {
                return;
            }
            std::ofstream{f.root / "x.txt"} << "x";
            f.show(f.root, mode);
            f.drag(f.root, "x.txt");
            Point at = f.point_of(f.root, "album");
            if (moment == 0) {
                f.move(at);  // before it opens
            } else {
                f.rest(at, f.album);
            }
            if (moment == 2) {
                f.draw();  // drawn while it may still load
            }
            if (moment >= 3) {
                f.arrive();
            }
            if (moment == 4) {  // the hand moves as it lets go, over an entry that has just come
                f.browser.drop_event({.kind = DropEvent::Kind::motion,
                                      .x = f.point_of(f.album, "other").first,
                                      .y = f.point_of(f.album, "other").second});
                at = f.point_of(f.album, "other");
            }
            CHECK(f.dnd.accepted);
            f.drop(at);
            CHECK(listing(f.album) == Names{"deep", "other", "x.txt"});
            CHECK(listing(f.album / "deep") == Names{"deeper"});
            CHECK(listing(f.album / "other").empty());
            CHECK_FALSE(fs::exists(f.root / "x.txt"));
        }
    }
}

TEST_CASE("open on drag: time alone or a move alone never changes where the drop goes") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::details);
    f.drag_foreign(f.photos / "P1.ORF");
    const Point at = f.point_of(f.root, "album");
    f.rest(at, f.album);
    f.arrive();
    f.wait(HoverFixture::kSettle * 3);  // long, without moving
    CHECK(f.browser.drop_mark().covers(f.album));
    CHECK(f.shown() == f.album);  // and nothing opens further under a still pointer
    f.move({at.first + 5.0F, at.second});
    CHECK(f.browser.drop_mark().covers(f.album));
    // Out of the folder opened, nothing takes it until it has settled.
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
    REQUIRE(f.shown() == f.root);
    f.draw();
    f.rest(at, f.album);
    f.arrive();
    f.move(f.place(f.album));
    CHECK_FALSE(f.dnd.accepted);

    // Both: the ordinary targets are back, by themselves once the time is up.
    const Point deep = f.point_of(f.album, "deep");
    f.move({deep.first + 1.0F, deep.second});
    REQUIRE(run_until(f.loop, [&] {
        return f.browser.drop_mark().name == "deep" || f.browser.drop_mark().name.empty();
    }));
    f.wait(HoverFixture::kSettle);
    f.move(f.point_of(f.album, "other"));
    CHECK(f.browser.drop_mark().name == "other");
    f.drop(f.point_of(f.album, "other"));
    CHECK(listing(f.album / "other") == Names{"P1.ORF", "P1.ORF.xmp"});
    CHECK(f.shown() == f.album);  // where the file went
}

TEST_CASE("open on drag: what is marked takes the drop, though the list changed under it") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    std::ofstream{f.root / "x.txt"} << "x";
    f.show(f.root, Browser::Mode::details);
    f.drag(f.root, "x.txt");
    const Point first = f.point_of(f.root, "album");
    f.rest(first, f.album);
    f.land(first);
    const Point other = f.point_of(f.album, "other");
    f.move(other);
    REQUIRE(f.browser.drop_mark().name == "other");
    // A folder that sorts before it comes: another entry is under the still pointer.
    fs::create_directories(f.album / "aaa");
    REQUIRE(run_until(f.loop, [&] { return f.browser.details().folder()->entries().size() == 3; }));
    f.draw();
    CHECK(f.browser.drop_mark().name == "other");
    REQUIRE(f.hit(other.first, other.second));
    CHECK(f.point_of(f.album, "other") != other);
    SUBCASE("dropped") {
        f.drop(other);
        CHECK(listing(f.album / "other") == Names{"x.txt"});
        CHECK(listing(f.album / "deep") == Names{"deeper"});
        CHECK(listing(f.album / "aaa").empty());
    }
    SUBCASE("or sorted the other way, and held: what is not marked does not open") {
        f.browser.details().sort_by(nordend::views::DetailsView::Field::name);
        f.draw();
        f.wait(HoverFixture::kRest * 3);
        CHECK((f.shown() == f.album || f.shown() == f.album / "other"));
    }
}

TEST_CASE("open on drag: another folder shown under a still pointer takes nothing") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    std::ofstream{f.root / "x.txt"} << "x";
    f.show(f.root, Browser::Mode::details);
    f.drag(f.root, "x.txt");
    const Point at = f.point_of(f.root, "album");
    f.move(at);
    REQUIRE(f.browser.drop_mark().name == "album");
    f.show(f.photos, Browser::Mode::details);
    f.drop(at);
    CHECK(fs::exists(f.root / "x.txt"));
    CHECK(listing(f.album) == Names{"deep", "other"});
    CHECK(listing(f.photos) == Names{"P1.ORF", "P1.ORF.xmp", "P2.ORF"});
}

TEST_CASE("open on drag: a list that scrolls at its edge marks what comes under the pointer") {
    for (const Browser::Mode mode : kModes) {
        CAPTURE(static_cast<int>(mode));
        HoverFixture f;
        if (!f.gl) {
            return;
        }
        for (int i = 100; i < 400; ++i) {
            fs::create_directories(f.album / std::to_string(i));
        }
        f.show(f.album, mode);
        f.browser.set_open_on_drag(false);
        f.drag_foreign(f.photos / "P1.ORF");
        // The lowest folder drawn: the edge that scrolls.
        std::optional<Point> low;
        for (float y = kHeight; y > 0.0F && !low; y -= 2.0F) {
            for (float x = 0.0F; x < kWidth && !low; x += 5.0F) {
                if (const auto found = f.hit(x, y); found && found->entry && found->on_item) {
                    low = {x, y};
                }
            }
        }
        REQUIRE(low);
        const Point at = low.value_or(Point{});
        f.move(at);
        const std::string first = f.browser.drop_mark().name;
        REQUIRE_FALSE(first.empty());
        CHECK(run_until(f.loop, [&] {
            f.draw();
            const std::string& now = f.browser.drop_mark().name;
            return !now.empty() && now != first;
        }));
        f.browser.drop_event({.kind = DropEvent::Kind::leave});
    }
}

TEST_CASE("open on drag: the folder opened goes before the drop: nothing is lost") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    std::ofstream{f.root / "x.txt"} << "x";
    f.show(f.root, Browser::Mode::details);
    const Point at = f.point_of(f.root, "album");
    f.drag(f.root, "x.txt");
    f.rest(at, f.album);
    f.arrive();
    SUBCASE("deleted") {
        fs::remove_all(f.album);
        f.drop(at);
        CHECK_FALSE(fs::exists(f.album));
    }
    SUBCASE("its device unplugged: back first, and the drop goes nowhere") {
        const std::vector<nordend::fs::Place> without = f.browser.sidebar().places();
        std::vector<nordend::fs::Place> with = without;
        with.push_back({.section = nordend::fs::Place::Section::drives,
                        .label = "Phone",
                        .path = f.album,
                        .icon = "phone",
                        .disk = {},
                        .network = {.uri = "mtp://phone/", .mounted = true}});
        with.back().network.mount_point = f.album;
        f.browser.set_places(with);
        f.move(at);
        REQUIRE(f.shown() == f.album);
        f.browser.set_places(without);
        CHECK(f.shown() == f.root);
        f.arrive();
        SUBCASE("under a still pointer") { f.drop(at); }
        SUBCASE("or over another folder at once") {
            const Point sub = f.point_of(f.root, "sub");
            f.move(sub);
            CHECK_FALSE(f.dnd.accepted);
            f.drop(sub);
        }
        CHECK(listing(f.album) == Names{"deep", "other"});
        CHECK(listing(f.root / "sub") == Names{"inner"});
    }
    CHECK(fs::exists(f.root / "x.txt"));
}

TEST_CASE("open on drag: Ctrl copies and Shift moves, as held at the drop") {
    for (const bool copy : {true, false}) {
        CAPTURE(copy);
        HoverFixture f;
        if (!f.gl) {
            return;
        }
        std::ofstream{f.root / "x.txt"} << "x";
        f.show(f.root, Browser::Mode::details);
        const Point at = f.point_of(f.root, "album");
        f.drag(f.root, "x.txt");
        f.dnd.modifiers = {.ctrl = !copy, .shift = copy};  // the other one until it has opened
        f.rest(at, f.album);
        f.arrive();
        f.dnd.modifiers = {.ctrl = copy, .shift = !copy};
        f.drop(at);
        CHECK(fs::exists(f.album / "x.txt"));
        CHECK(fs::exists(f.root / "x.txt") == copy);
    }
}

TEST_CASE("open on drag: giving up brings back the folder, the selection and the history") {
    for (const Browser::Mode mode : kModes) {
        CAPTURE(static_cast<int>(mode));
        for (const int how : {0, 1, 2}) {
            CAPTURE(how);
            HoverFixture f;
            if (!f.gl) {
                return;
            }
            if (mode == Browser::Mode::columns) {
                f.browser.reveal(f.root, f.photos / "P2.ORF");
                REQUIRE(f.settle());
            } else {
                f.show(f.root, mode);
            }
            const fs::path before = f.shown();
            const std::size_t columns = f.browser.columns().column_count();
            const std::size_t steps = f.browser.history().size();
            const std::string dragged = mode == Browser::Mode::columns ? "P1.ORF" : "sub";
            const fs::path from = mode == Browser::Mode::columns ? f.photos : f.root;
            CHECK(f.browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now()));
            f.draw();
            const Names chosen = f.selected(from);
            REQUIRE(chosen.size() == 3);
            const std::size_t in_order = f.browser.columns().focus();
            if (mode != Browser::Mode::columns) {
                // The selection holds album, which is dragged then: another program's file.
                f.drag_foreign(f.photos / "P1.ORF");
            } else {
                f.drag(from, dragged);
            }
            const Point album = f.point_of(f.root, "album");
            f.rest(album, f.album);
            f.land(album);
            const Point deep = f.point_of(f.album, "deep");
            f.rest(deep, f.album / "deep");  // and one further
            f.arrive();
            if (how == 0 && f.browser.dragging()) {
                CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
                CHECK(f.dnd.cancelled == 1);
            } else if (how == 1 && f.browser.dragging()) {
                f.browser.drop_event({.kind = DropEvent::Kind::leave});
                CHECK(f.shown() == f.album / "deep");  // it may come back
                f.browser.drag_ended(true);            // into another program
            } else {
                f.browser.drop_event({.kind = DropEvent::Kind::leave});
                f.browser.drag_ended();
            }
            f.arrive();
            CHECK(f.shown() == before);
            CHECK(f.browser.columns().column_count() == columns);
            CHECK(f.browser.columns().focus() == in_order);
            CHECK(f.selected(from) == chosen);
            CHECK(f.browser.history().size() == std::max(steps, 1UZ));
            CHECK(f.browser.drop_mark().directory.empty());
            CHECK(listing(f.root) == Names{"album", "photos", "sub"});
        }
    }
}

TEST_CASE("open on drag: from the sidebar and the breadcrumb, and back from there") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    f.drag(f.photos, "P2.ORF");
    f.rest(f.place(f.album), f.album);
    f.land(f.place(f.album));
    CHECK(f.shown() == f.album);
    f.browser.drag_ended();
    CHECK(f.shown() == f.photos);
    f.draw();

    // A step up, then into a folder beside: dropped there, the view stays.
    f.drag(f.photos, "P2.ORF");
    const Point step = f.crumb(f.root);
    f.rest(step, f.root);
    f.land(step);
    f.move(f.point_of(f.root, "sub"));
    CHECK(f.browser.drop_mark().name == "sub");
    f.drop(f.point_of(f.root, "sub"));
    CHECK(listing(f.root / "sub") == Names{"P2.ORF", "inner"});
    CHECK(f.shown() == f.root);
    CHECK(f.browser.history().back().folder == f.root);

    // Dropped on a place: the file goes there, the view back to where it was.
    f.show(f.photos, Browser::Mode::details);
    f.drag(f.photos, "P1.ORF");
    const Point up = f.crumb(f.root);
    f.rest(up, f.root);
    f.land(up);
    f.move(f.place(f.album));
    f.drop(f.place(f.album));
    CHECK(fs::exists(f.album / "P1.ORF"));
    CHECK(f.shown() == f.photos);
}

TEST_CASE("open on drag: a tab shows its folder, which takes nothing until it has settled") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.album, Browser::Mode::details);
    f.browser.open_tab(f.photos, true);
    REQUIRE(f.settle());
    REQUIRE(f.browser.active_tab() == 1);
    const auto tab = [&f](std::size_t index) {
        const nordend::ui::Rect& rect = f.browser.tab_bar().tab_rects().at(index);
        return Point{rect.x + 20.0F, rect.y + (rect.height / 2.0F)};
    };
    f.drag(f.photos, "P1.ORF");
    f.move(tab(0));
    REQUIRE(run_until(f.loop, [&] { return f.browser.active_tab() == 0; }));
    f.arrive();
    CHECK_FALSE(f.dnd.accepted);
    f.move(f.point_of(f.album, "deep"));  // too soon
    CHECK_FALSE(f.dnd.accepted);
    f.wait(HoverFixture::kSettle + 20ms);
    CHECK(f.browser.drop_mark().name == "deep");
    SUBCASE("dropped") {
        f.drop(f.point_of(f.album, "deep"));
        CHECK(listing(f.album / "deep") == Names{"P1.ORF", "P1.ORF.xmp", "deeper"});
        CHECK(f.browser.active_tab() == 0);
    }
    SUBCASE("given up") {
        CHECK(f.browser.key(key(XKB_KEY_Escape), Browser::Clock::now()));
        CHECK(f.browser.active_tab() == 1);
        CHECK(f.shown() == f.photos);
    }
}

TEST_CASE("open on drag: in the other pane of a split tab; giving up brings the focus back") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.photos, Browser::Mode::details);
    f.browser.open_in_other_pane(f.root);
    REQUIRE(f.settle());
    REQUIRE_FALSE(f.browser.secondary_active());
    f.drag(f.photos, "P1.ORF");
    f.browser.switch_pane();  // to find the point in the other pane
    f.draw();
    const Point album = f.point_of(f.root, "album");
    f.browser.switch_pane();
    f.draw();
    f.move(album);
    REQUIRE(run_until(f.loop, [&] { return f.browser.secondary_active(); }));
    CHECK(f.shown() == f.album);
    f.arrive();
    SUBCASE("given up") {
        f.browser.drag_ended();
        CHECK_FALSE(f.browser.secondary_active());
        CHECK(f.shown() == f.photos);
        f.browser.switch_pane();
        CHECK(f.shown() == f.root);
    }
    SUBCASE("dropped") {
        f.drop(album);
        CHECK(fs::exists(f.album / "P1.ORF"));
        CHECK(f.shown() == f.album);
        f.browser.switch_pane();
        CHECK(f.shown() == f.photos);
    }
}

TEST_CASE("open on drag: not the dragged folder, the trash, an archive or an automount") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", f.root / "basic.zip");
    f.show(f.root, Browser::Mode::details);
    const auto stays = [&f](Point at) {
        f.move(at);
        f.wait(HoverFixture::kRest * 4);
        CHECK(f.shown() == f.root);
    };
    f.drag(f.root, "album");
    stays(f.point_of(f.root, "album"));
    stays(f.place(f.album));  // the same folder, from the sidebar
    stays(f.place(nordend::fs::trash_path()));
    stays(f.point_of(f.root, "basic.zip"));
    stays(f.point_of(f.root, ""));

    // An automount not set off yet, by the mount table alone.
    const fs::path mounts = f.dir.path / "mountinfo";
    std::ofstream{mounts} << "1 0 0:1 / / rw - btrfs /dev/a rw\n2 1 0:2 / " + f.photos.string() +
                                 " rw - autofs systemd-1 rw\n";
    f.browser.set_mountinfo(mounts);
    stays(f.point_of(f.root, "photos"));

    // Off, nothing opens; on again it does.
    f.browser.set_mountinfo("/proc/self/mountinfo");
    f.browser.set_open_on_drag(false);
    f.move(f.point_of(f.root, ""));
    stays(f.point_of(f.root, "photos"));
    f.browser.set_open_on_drag(true);
    f.move(f.point_of(f.root, ""));
    f.rest(f.point_of(f.root, "photos"), f.photos);
}

TEST_CASE("open on drag: passing over folders opens none; a name being typed is left alone") {
    HoverFixture f;
    if (!f.gl) {
        return;
    }
    f.show(f.root, Browser::Mode::details);
    f.drag_foreign(f.photos / "P1.ORF");
    for (int i = 0; i < 8; ++i) {
        f.move(f.point_of(f.root, i % 2 == 0 ? "album" : "sub"));
        f.wait(HoverFixture::kRest / 3);
    }
    CHECK(f.shown() == f.root);
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
    f.wait(HoverFixture::kRest * 3);
    CHECK(f.shown() == f.root);

    f.browser.details().folder()->select_name("sub");
    f.browser.start_rename();
    REQUIRE(run_until(f.loop, [&] { return f.browser.name_editor().active(); }));
    f.draw();
    f.move(f.point_of(f.root, "album"));
    f.wait(HoverFixture::kRest * 4);
    CHECK(f.shown() == f.root);
    CHECK(f.browser.name_editor().active());
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
    CHECK(f.browser.name_editor().active());
    CHECK(fs::exists(f.root / "sub"));
}

TEST_CASE("drag: non-contiguous selection, hidden files, folder mix, and search results") {
    Fixture f;
    if (!f.gl) {
        return;
    }
    fs::create_directories(f.photos / "dir_in");
    std::ofstream{f.photos / ".hidden.txt"} << "h";
    std::ofstream{f.photos / "z.txt"} << "z";

    f.browser.set_show_hidden(true);
    f.show(f.photos, Browser::Mode::details);
    const auto select_names = [&](const Names& names) {
        const auto folder = f.browser.details().folder();
        REQUIRE(folder != nullptr);
        folder->set_cursor(std::nullopt);
        for (const std::string& name : names) {
            const auto& entries = folder->entries();
            const auto it = std::ranges::find(entries, name, &nordend::fs::Entry::name);
            REQUIRE(it != entries.end());
            folder->set_cursor(static_cast<std::size_t>(it - entries.begin()),
                               nordend::views::SelectMode::toggle);
        }
        f.draw();
    };

    // Non-contiguous selection picked out of order, including a hidden file.
    select_names({"z.txt", ".hidden.txt", "P1.ORF"});
    f.drag(f.photos, "z.txt");
    REQUIRE(f.dnd.started.size() == 3);
    CHECK(nordend::views::parse_uri_list(f.dnd.started[0].second).paths ==
          std::vector<fs::path>{f.photos / ".hidden.txt", f.photos / "P1.ORF", f.photos / "z.txt"});
    f.browser.drag_ended();

    // A mix of folder and file is not accepted in the sidebar bookmark zone.
    const std::pair<float, float> below{60.0F, 600.0F};
    REQUIRE(f.browser.sidebar().in_bookmark_zone(below.first, below.second));
    select_names({"P1.ORF", "dir_in"});
    f.drag(f.photos, "dir_in");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = below.first, .y = below.second});
    CHECK_FALSE(f.dnd.accepted);
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
    f.browser.drag_ended();

    // Several non-contiguous folders only: accepted in the sidebar bookmark zone.
    f.show(f.root, Browser::Mode::details);
    select_names({"sub", "album"});
    f.drag(f.root, "sub");
    f.browser.drop_event({.kind = DropEvent::Kind::enter, .x = below.first, .y = below.second});
    CHECK(f.dnd.accepted);
    f.browser.drop_event({.kind = DropEvent::Kind::leave});
    f.browser.drag_ended();

    // Non-contiguous entries in search results (names with folder paths).
    const fs::path results = nordend::fs::search_path(f.root, "p");
    f.show(results, Browser::Mode::details);
    select_names({"photos/P2.ORF", "photos/P1.ORF"});
    f.drag(results, "photos/P2.ORF");
    REQUIRE_FALSE(f.dnd.started.empty());
    CHECK(nordend::views::parse_uri_list(f.dnd.started[0].second).paths ==
          std::vector<fs::path>{f.photos / "P1.ORF", f.photos / "P2.ORF"});
    f.browser.drag_ended();
}
