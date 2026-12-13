#include "nordend/views/quick_look.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/formats/image/load.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::views::Browser;
using nordend::views::QuickLook;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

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

// dir/{sub/, a.png (48x32), b.jpg (EXIF orientation 6: 32x48 upright), notes.txt}
struct Fixture {
    nordend::test::TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    explicit Fixture(bool sniff = true) {
        fs::create_directory(dir.path / "sub");
        fs::copy_file(kData / "blocks.png", dir.path / "a.png");
        fs::copy_file(kData / "blocks-orient6.jpg", dir.path / "b.jpg");
        std::ofstream{dir.path / "notes.txt"} << "notes";
        browser.open(dir.path);
        // Nothing is drawn here: ask for the types the views would sniff for their rows.
        run_until(loop, [this] { return !browser.loading(); });
        if (sniff) {
            browser.columns().column(0).folder().sniff(0, 10);
        }
    }

    // Loaded, and every entry's type known (a name like a.png may need its content).
    bool settle() {
        return run_until(loop, [this] {
            const auto& folder = browser.columns().column(0).folder();
            for (const nordend::fs::Entry& entry : folder.entries()) {
                if (folder.mime_of(entry) == nordend::fs::kUnknownMime) {
                    return false;
                }
            }
            return !browser.loading();
        });
    }

    void press(xkb_keysym_t key, nordend::ui::Modifiers modifiers = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = key;
        event.modifiers = modifiers;
        browser.key(event, Browser::Clock::now());
    }

    using Size = std::optional<std::pair<std::uint32_t, std::uint32_t>>;

    Size image_size() { return browser.quick_look().image_size(); }
};

}  // namespace

TEST_CASE("quick look: Space opens it on the cursor, arrows walk, Space and Escape close") {
    Fixture f;
    REQUIRE(f.settle());
    auto& look = f.browser.quick_look();
    f.press(XKB_KEY_space);  // no cursor yet: nothing to show
    CHECK_FALSE(look.is_open());

    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_Down);  // a.png
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    CHECK(look.shown() == "a.png");
    REQUIRE(f.settle());
    CHECK(f.image_size() == Fixture::Size{{48, 32}});

    f.press(XKB_KEY_Down);  // the view moves, Quick Look follows
    CHECK(look.shown() == "b.jpg");
    REQUIRE(f.settle());
    CHECK(f.image_size() == Fixture::Size{{32, 48}});  // upright

    f.press(XKB_KEY_Down);  // text: a page of lines
    CHECK(look.shown() == "notes.txt");
    REQUIRE(f.settle());
    CHECK_FALSE(f.image_size());
    REQUIRE(look.content() != nullptr);
    const auto* text = std::get_if<nordend::preview::Text>(look.content());
    REQUIRE(text != nullptr);
    CHECK(text->lines == std::vector<std::string>{"notes"});

    f.press(XKB_KEY_Up);
    f.press(XKB_KEY_Escape);
    CHECK_FALSE(look.is_open());
    CHECK(f.browser.columns().column(0).folder().cursor_entry()->name == "b.jpg");

    f.press(XKB_KEY_space);
    CHECK(look.is_open());
    f.press(XKB_KEY_space);
    CHECK_FALSE(look.is_open());
}

TEST_CASE("quick look: Escape closes it without reaching the view's selection") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down);                   // a.png
    f.press(XKB_KEY_Down, {.shift = true});  // a.png, b.jpg
    auto& folder = f.browser.columns().column(0).folder();
    REQUIRE(folder.selected_count() == 2);

    f.press(XKB_KEY_space);
    CHECK(f.browser.quick_look().shown() == "b.jpg");
    f.press(XKB_KEY_Escape);
    CHECK_FALSE(f.browser.quick_look().is_open());
    CHECK(folder.selected_count() == 2);  // a second Escape would collapse it

    f.press(XKB_KEY_space, {.ctrl = true});  // Ctrl+Space is selection, not Quick Look
    CHECK_FALSE(f.browser.quick_look().is_open());
    CHECK(folder.selected_count() == 1);
}

TEST_CASE("quick look: works over the grid, and a click closes it") {
    Fixture f;
    REQUIRE(f.settle());
    f.press(XKB_KEY_2, {.ctrl = true});
    f.press(XKB_KEY_Right);  // sub
    f.press(XKB_KEY_Right);  // a.png
    f.press(XKB_KEY_space);
    CHECK(f.browser.quick_look().shown() == "a.png");
    f.press(XKB_KEY_Right);
    CHECK(f.browser.quick_look().shown() == "b.jpg");
    nordend::ui::PointerEvent click;
    click.kind = nordend::ui::PointerEvent::Kind::press;
    click.button = nordend::ui::PointerButton::left;
    f.browser.pointer(click, Browser::Clock::now());
    CHECK_FALSE(f.browser.quick_look().is_open());
}

TEST_CASE("quick look: an image whose type is still unknown is shown once it is sniffed") {
    Fixture f{false};
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down);  // a.png: its name alone does not decide its type
    auto& folder = f.browser.columns().column(0).folder();
    REQUIRE(folder.mime_of(*folder.cursor_entry()) == nordend::fs::kUnknownMime);
    f.press(XKB_KEY_space);
    REQUIRE(f.browser.quick_look().is_open());
    REQUIRE(f.settle());  // Quick Look asked for its type; meanwhile, the information card
    CHECK_FALSE(f.image_size());
    f.browser.quick_look().follow(f.browser.columns().focused_folder());  // as every frame does
    REQUIRE(f.settle());
    CHECK(f.image_size() == Fixture::Size{{48, 32}});
}

TEST_CASE("quick look: a folder's card counts its entries; a wheel turn over text is taken") {
    Fixture f;
    REQUIRE(f.settle());
    auto& look = f.browser.quick_look();
    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_space);
    REQUIRE(f.settle());
    REQUIRE(look.content() != nullptr);
    const auto* info = std::get_if<nordend::preview::Info>(look.content());
    REQUIRE(info != nullptr);
    CHECK(info->items == std::optional<std::uint64_t>{0});
    CHECK(info->permissions.front() == 'd');

    f.press(XKB_KEY_End);  // notes.txt
    REQUIRE(f.settle());
    nordend::ui::PointerEvent wheel;
    wheel.kind = nordend::ui::PointerEvent::Kind::scroll;
    wheel.wheel_y = 3.0F;
    f.browser.pointer(wheel, Browser::Clock::now());
    CHECK(look.is_open());  // scrolling does not close it
    CHECK(look.shown() == "notes.txt");
}

TEST_CASE("quick look: Ctrl+A and Ctrl+C take a text page's text, not the files") {
    Fixture f;
    std::ofstream{f.dir.path / "notes.txt"} << "first line\nsecond line\n";
    std::vector<nordend::views::SystemClipboard::Format> offered;
    nordend::views::SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
        offered = std::move(formats);
    };
    f.browser.set_system_clipboard(std::move(clipboard));
    REQUIRE(f.settle());
    auto& look = f.browser.quick_look();
    f.press(XKB_KEY_End);  // notes.txt
    f.press(XKB_KEY_space);
    REQUIRE(f.settle());
    REQUIRE(look.shows_text());
    // Nothing selected: Ctrl+C copies the file, as without Quick Look.
    f.press(XKB_KEY_c, {.ctrl = true});
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front().first == "x-special/gnome-copied-files");
    f.press(XKB_KEY_a, {.ctrl = true});
    CHECK(look.selected_text() == "first line\nsecond line");
    f.press(XKB_KEY_c, {.ctrl = true});
    REQUIRE(offered.size() == 3);
    CHECK(offered.front().first == "text/plain;charset=utf-8");
    CHECK(offered.front().second == "first line\nsecond line");
    CHECK(look.is_open());
    // Walking to another entry drops the selection.
    f.press(XKB_KEY_Up);
    CHECK(look.selected_text().empty());
}

TEST_CASE("quick look: on a text page the pointer selects; a click beside it closes") {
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
    // Ten lines of the same words: the page's middle is on one of them.
    std::ofstream notes{f.dir.path / "notes.txt"};
    for (int i = 0; i < 10; ++i) {
        notes << "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi\n";
    }
    notes.close();
    REQUIRE(f.settle());
    auto& look = f.browser.quick_look();
    f.press(XKB_KEY_End);
    f.press(XKB_KEY_space);
    REQUIRE(f.settle());
    REQUIRE(look.shows_text());
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    draw();
    const auto pointer = [&](nordend::ui::PointerEvent::Kind kind, float x, float y, int clicks) {
        nordend::ui::PointerEvent event;
        event.kind = kind;
        event.x = x;
        event.y = y;
        event.button = nordend::ui::PointerButton::left;
        event.click_count = clicks;
        f.browser.pointer(event, Browser::Clock::now());
    };
    using Kind = nordend::ui::PointerEvent::Kind;
    // A double click in the middle of the page: a whole word, Quick Look still open.
    const float middle_x = width / 2.0F;
    const float middle_y = (height - 44.0F) / 2.0F;
    pointer(Kind::press, middle_x, middle_y, 2);
    pointer(Kind::release, middle_x, middle_y, 2);
    CHECK(look.is_open());
    const std::string word = look.selected_text();
    CHECK_FALSE(word.empty());
    CHECK(word.find(' ') == std::string::npos);
    // A drag down three lines: more than a line, from that word on.
    pointer(Kind::press, middle_x, middle_y, 1);
    pointer(Kind::motion, middle_x, middle_y + (3.0F * QuickLook::kTextLineHeight), 0);
    pointer(Kind::release, middle_x, middle_y + (3.0F * QuickLook::kTextLineHeight), 0);
    CHECK(std::ranges::count(look.selected_text(), '\n') == 3);
    draw();  // the selection drawn behind the text
    // Beside the page: Quick Look closes.
    pointer(Kind::press, 5.0F, 5.0F, 1);
    CHECK_FALSE(look.is_open());
}

TEST_CASE("quick look: a log opens at its end; keys and Shift+wheel move a text page") {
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
    // A log longer than what is read (256 KiB), lines longer than the page is wide.
    {
        std::ofstream log{f.dir.path / "z.log"};
        for (int i = 0; i < 4000; ++i) {
            log << "2026-11-09 12:00:00 line " << i << ' ' << std::string(100, 'x') << '\n';
        }
    }
    // Written after the folder was read: wait until it is listed.
    REQUIRE(run_until(f.loop, [&] {
        const auto& entries = f.browser.columns().column(0).folder().entries();
        return std::ranges::any_of(
            entries, [](const nordend::fs::Entry& entry) { return entry.name == "z.log"; });
    }));
    REQUIRE(f.settle());
    auto& look = f.browser.quick_look();
    const auto draw = [&] {
        renderer.begin_frame(width, height, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    f.press(XKB_KEY_End);  // z.log
    f.press(XKB_KEY_space);
    REQUIRE(f.settle());
    REQUIRE(look.shows_text());
    const auto* text = std::get_if<nordend::preview::Text>(look.content());
    REQUIRE(text != nullptr);
    CHECK(text->tail);
    CHECK(text->lines.back().starts_with("2026-11-09 12:00:00 line 3999 "));
    draw();
    auto& down = look.text_scroller();
    CHECK(down.offset() == down.max_offset());  // its newest lines in sight
    CHECK(down.max_offset() > 0.0F);
    // Home and End reach the top and the bottom; Page Down goes down a page.
    // Scrolling glides in time: draw until it has arrived.
    const auto settle_scroll = [&] {
        const auto until = Browser::Clock::now() + 2s;
        while (look.animating(Browser::Clock::now()) && Browser::Clock::now() < until) {
            draw();
        }
        draw();
    };
    f.press(XKB_KEY_Home);
    settle_scroll();
    CHECK(down.offset() == 0.0F);
    f.press(XKB_KEY_Page_Down);
    settle_scroll();
    CHECK(down.offset() > 0.0F);
    CHECK(down.offset() < down.max_offset());
    f.press(XKB_KEY_End);
    settle_scroll();
    CHECK(std::abs(down.offset() - down.max_offset()) < 1.0F);  // a glide stops within a pixel
    CHECK(look.shown() == "z.log");  // the keys moved the page, not the folder's cursor
    // Shift+wheel: sideways, the lines being wider than the page.
    auto& sideways = look.text_sideways();
    CHECK(sideways.max_offset() > 0.0F);
    nordend::ui::PointerEvent wheel;
    wheel.kind = nordend::ui::PointerEvent::Kind::scroll;
    wheel.x = width / 2.0F;
    wheel.y = height / 2.0F;
    wheel.wheel_y = 2.0F;
    wheel.modifiers = {.shift = true};
    f.browser.pointer(wheel, Browser::Clock::now());
    settle_scroll();
    CHECK(sideways.offset() > 0.0F);
    // The next file starts at its left and top again.
    f.press(XKB_KEY_Up);
    REQUIRE(f.settle());
    draw();
    CHECK(sideways.offset() == 0.0F);
}

TEST_CASE("quick look: the next image does not flash the file's icon before it arrives") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 480;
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
    fs::copy_file(kData / "blocks.png", f.dir.path / "c.png");
    fs::copy_file(kData / "blocks.png", f.dir.path / "d.png");
    REQUIRE(run_until(
        f.loop, [&f] { return f.browser.columns().column(0).folder().entries().size() == 6; }));
    f.browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(f.settle());
    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_Down);  // a.png
    f.press(XKB_KEY_space);
    REQUIRE(f.settle());
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down);
    f.press(XKB_KEY_Down);  // d.png, past the neighbour made in advance: nothing back yet
    REQUIRE(f.browser.quick_look().shown() == "d.png");
    f.browser.quick_look().follow(f.browser.columns().focused_folder());  // as every frame does
    REQUIRE(f.browser.quick_look().loading());
    renderer.begin_frame(width, height, 1.0F, {});
    f.browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                   Browser::Clock::now() + 1s);
    renderer.end_frame();
    // The icon's bottom (96 px, centred over the image's area), below the list's rows and left of
    // the column's edge: only the dimmed list behind.
    constexpr std::int32_t across = 96;
    constexpr std::int32_t down = 52;
    std::vector<std::uint32_t> middle(static_cast<std::size_t>(across) * down);
    glReadPixels((width - across) / 2, 214, across, down, GL_RGBA, GL_UNSIGNED_BYTE, middle.data());
    CHECK(std::ranges::count(middle, middle.front()) == std::ssize(middle));
}

TEST_CASE("quick look: Ctrl+C and Ctrl+O / Enter act on the shown file only and keep it open") {
    Fixture f;
    std::ofstream{f.dir.path / "notes.txt"} << "hello\nworld\n";
    REQUIRE(f.settle());

    std::vector<nordend::views::SystemClipboard::Format> offered;
    nordend::views::SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
        offered = std::move(formats);
    };
    f.browser.set_system_clipboard(std::move(clipboard));

    std::vector<std::pair<fs::path, std::vector<std::string>>> opened;
    f.browser.set_open_handler(
        [&](const fs::path& directory, const std::vector<nordend::fs::Entry>& files) {
            std::vector<std::string> names;
            names.reserve(files.size());
            for (const nordend::fs::Entry& file : files) {
                names.push_back(file.name);
            }
            opened.emplace_back(directory, std::move(names));
            if (!opened.back().second.empty()) {
                f.browser.show_message("Opening " + opened.back().second.front(), false);
            }
        });

    auto& look = f.browser.quick_look();
    // Select three files (a.png, b.jpg, notes.txt); cursor lands on notes.txt.
    f.press(XKB_KEY_Down);                   // sub
    f.press(XKB_KEY_Down);                   // a.png
    f.press(XKB_KEY_Down, {.shift = true});  // a.png, b.jpg
    f.press(XKB_KEY_Down, {.shift = true});  // a.png, b.jpg, notes.txt
    REQUIRE(f.browser.columns().column(0).folder().selected_count() == 3);

    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "notes.txt");
    REQUIRE(f.settle());
    REQUIRE(look.shows_text());

    // Ctrl+C without text selection copies only the shown file (not all 3 selected files).
    f.press(XKB_KEY_c, {.ctrl = true});
    CHECK(look.is_open());
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front().first == "x-special/gnome-copied-files");
    CHECK(offered.front().second.find("notes.txt") != std::string::npos);
    CHECK(offered.front().second.find("a.png") == std::string::npos);
    CHECK(offered.front().second.find("b.jpg") == std::string::npos);
    CHECK(look.notice().find("notes.txt") != std::string::npos);
    CHECK(look.notice_pending());

    // Selecting text on the text page still makes Ctrl+C copy text.
    f.press(XKB_KEY_a, {.ctrl = true});
    f.press(XKB_KEY_c, {.ctrl = true});
    CHECK(look.is_open());
    REQUIRE_FALSE(offered.empty());
    CHECK(offered.front().first == "text/plain;charset=utf-8");
    CHECK(offered.front().second == "hello\nworld");

    // Ctrl+O, Enter and KP_Enter each open only the shown file without closing Quick Look.
    f.press(XKB_KEY_o, {.ctrl = true});
    CHECK(look.is_open());
    REQUIRE(opened.size() == 1);
    CHECK(opened.back().first == f.dir.path);
    CHECK(opened.back().second == std::vector<std::string>{"notes.txt"});
    CHECK(look.notice() == "Opening notes.txt");

    f.press(XKB_KEY_Return);
    CHECK(look.is_open());
    REQUIRE(opened.size() == 2);
    CHECK(opened.back().second == std::vector<std::string>{"notes.txt"});

    f.press(XKB_KEY_KP_Enter);
    CHECK(look.is_open());
    REQUIRE(opened.size() == 3);
    CHECK(opened.back().second == std::vector<std::string>{"notes.txt"});

    // Notice expires cleanly with a one-shot timer; closing clears any pending timer.
    look.show_notice("Brief notice", false, 20ms);
    CHECK(look.notice() == "Brief notice");
    CHECK(look.notice_pending());
    REQUIRE(run_until(f.loop, [&] { return look.notice().empty(); }));
    CHECK_FALSE(look.notice_pending());

    // Ctrl+A on a non-text Quick Look view is swallowed and does not select files underneath.
    opened.clear();
    f.press(XKB_KEY_Up);
    f.press(XKB_KEY_Up);
    f.press(XKB_KEY_Up);  // sub
    REQUIRE(look.shown() == "sub");
    REQUIRE(f.browser.columns().column(0).folder().selected_count() == 1);
    f.press(XKB_KEY_a, {.ctrl = true});
    CHECK(f.browser.columns().column(0).folder().selected_count() == 1);

    // Enter and Ctrl+O on a folder step into it just like Enter in the view underneath.
    f.press(XKB_KEY_Return);
    CHECK(opened.empty());
    CHECK(f.browser.columns().focused_folder()->path() == f.dir.path / "sub");
    f.press(XKB_KEY_BackSpace);
    REQUIRE(f.browser.columns().focused_folder()->path() == f.dir.path);
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "sub");
    f.press(XKB_KEY_o, {.ctrl = true});
    CHECK(opened.empty());
    CHECK(f.browser.columns().focused_folder()->path() == f.dir.path / "sub");
    f.press(XKB_KEY_BackSpace);
    REQUIRE(f.browser.columns().focused_folder()->path() == f.dir.path);
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "sub");

    // Drawing with an active notice (normal and narrow window) works without error.
    try {
        nordend::ui::Offscreen gl{640, 480};
        nordend::ui::FontSystem fonts;
        nordend::ui::Renderer renderer{fonts};
        nordend::ui::IconSet icons{fonts};
        look.show_notice("Copied to clipboard", false, 5s);
        renderer.begin_frame(640, 480, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, 640.0F, 480.0F}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now() + 1s);
        renderer.end_frame();
        renderer.begin_frame(640, 480, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, 120.0F, 480.0F}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now() + 1s);
        renderer.end_frame();
    } catch (const std::runtime_error& error) {
        // Offscreen GL unavailable in this environment; notice logic was still tested above.
        MESSAGE("no offscreen OpenGL: " << error.what());
    }

    // Closing clears notice and cancels its timer (no timers left in idle).
    look.show_notice("Still shown", false, 5s);
    REQUIRE(look.notice_pending());
    f.press(XKB_KEY_Escape);
    CHECK_FALSE(look.is_open());
    CHECK(look.notice().empty());
    CHECK_FALSE(look.notice_pending());

    // In --pick mode, Enter and Ctrl+O in Quick Look accept the shown file as Enter does.
    int picked = 0;
    std::vector<fs::path> last_picked;
    f.browser.set_pick(
        Browser::Pick{},
        [&](const Browser::Picked& result) {
            ++picked;
            last_picked = result.paths;
        },
        [] {});
    f.press(XKB_KEY_Down);  // a.png
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "a.png");
    f.press(XKB_KEY_a, {.ctrl = true});
    CHECK(f.browser.columns().column(0).folder().selected_count() == 1);
    f.press(XKB_KEY_Return);
    CHECK(picked == 1);
    CHECK(last_picked == std::vector<fs::path>{f.dir.path / "a.png"});
    f.press(XKB_KEY_o, {.ctrl = true});
    CHECK(picked == 2);
    CHECK(opened.empty());
}

TEST_CASE("quick look: if the shown file disappears in the background, actions follow instead") {
    Fixture f;
    REQUIRE(f.settle());

    std::vector<nordend::views::SystemClipboard::Format> offered;
    nordend::views::SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
        offered = std::move(formats);
    };
    f.browser.set_system_clipboard(std::move(clipboard));

    std::vector<std::string> opened;
    f.browser.set_open_handler(
        [&](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& files) {
            for (const nordend::fs::Entry& file : files) {
                opened.push_back(file.name);
            }
        });

    auto& look = f.browser.quick_look();
    const auto& folder = f.browser.columns().column(0).folder();
    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_Down);  // a.png
    f.press(XKB_KEY_Down);  // b.jpg
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "b.jpg");

    // Rename b.jpg behind Quick Look's back before the next frame calls follow().
    fs::rename(f.dir.path / "b.jpg", f.dir.path / "renamed.jpg");
    REQUIRE(run_until(f.loop, [&] {
        return folder.cursor_entry() != nullptr && folder.cursor_entry()->name == "renamed.jpg";
    }));
    REQUIRE(look.shown() == "b.jpg");

    // Ctrl+O updates Quick Look to the renamed entry without opening it.
    f.press(XKB_KEY_o, {.ctrl = true});
    CHECK(opened.empty());
    CHECK(look.is_open());
    CHECK(look.shown() == "renamed.jpg");

    // Same for Ctrl+C when the shown file is renamed again before follow().
    fs::rename(f.dir.path / "renamed.jpg", f.dir.path / "other.jpg");
    REQUIRE(run_until(f.loop, [&] {
        return folder.cursor_entry() != nullptr && folder.cursor_entry()->name == "other.jpg";
    }));
    REQUIRE(look.shown() == "renamed.jpg");

    f.press(XKB_KEY_c, {.ctrl = true});
    CHECK(offered.empty());
    CHECK(look.is_open());
    CHECK(look.shown() == "other.jpg");

    // Remove the shown file behind Quick Look's back: the cursor loses its entry, so Ctrl+O
    // follows (closing Quick Look) without opening anything.
    fs::remove(f.dir.path / "other.jpg");
    REQUIRE(run_until(
        f.loop, [&] { return folder.entries().size() == 3 && folder.cursor_entry() == nullptr; }));
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "other.jpg");

    f.press(XKB_KEY_o, {.ctrl = true});
    CHECK(opened.empty());
    CHECK_FALSE(look.is_open());

    // Same for Ctrl+C when a shown file disappears before follow().
    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_Down);  // a.png
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "a.png");

    fs::remove(f.dir.path / "a.png");
    REQUIRE(run_until(
        f.loop, [&] { return folder.entries().size() == 2 && folder.cursor_entry() == nullptr; }));
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "a.png");

    f.press(XKB_KEY_c, {.ctrl = true});
    CHECK(offered.empty());
    CHECK_FALSE(look.is_open());
}

TEST_CASE("quick look: Ctrl+O and Enter in the trash and inside an archive") {
    nordend::test::TempDir dir;

    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        explicit RestoreTrash(nordend::fs::TrashSources s) : saved{std::move(s)} {}

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }

        RestoreTrash(const RestoreTrash&) = delete;
        RestoreTrash& operator=(const RestoreTrash&) = delete;
        RestoreTrash(RestoreTrash&&) = delete;
        RestoreTrash& operator=(RestoreTrash&&) = delete;
    } restore_trash{nordend::fs::trash_sources()};

    const fs::path trash_home = dir.path / "Trash";
    nordend::fs::set_trash_sources({.home = trash_home, .tops = {}, .uid = ::geteuid()});

    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    std::ofstream{work / "gone.txt"} << "trashed";
    const fs::path archive_path = work / "basic.zip";
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "archive" / "basic.zip", archive_path);
    nordend::fs::forget_archive_trees();

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(trash_home);
    std::vector<std::string> opened;
    browser.set_open_handler(
        [&](const fs::path& /*directory*/, const std::vector<nordend::fs::Entry>& files) {
            for (const nordend::fs::Entry& file : files) {
                opened.push_back(file.name);
            }
        });

    const auto settle = [&] { return run_until(loop, [&] { return !browser.loading(); }); };
    const auto press = [&](xkb_keysym_t key, nordend::ui::Modifiers mods = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = key;
        event.modifiers = mods;
        browser.key(event, Browser::Clock::now());
    };

    // Trash a file, open Trash, open Quick Look: Enter/Ctrl+O explain why and Ctrl+C refuses.
    browser.go_to(work, "gone.txt");
    REQUIRE(settle());
    press(XKB_KEY_Delete);
    REQUIRE(run_until(loop, [&] { return !fs::exists(work / "gone.txt"); }));

    browser.open(nordend::fs::trash_path());
    REQUIRE(settle());
    REQUIRE(run_until(loop, [&] {
        const auto folder = browser.columns().focused_folder();
        return folder && !folder->entries().empty();
    }));
    press(XKB_KEY_Down);
    press(XKB_KEY_space);
    REQUIRE(browser.quick_look().is_open());
    press(XKB_KEY_Return);
    CHECK(browser.quick_look().is_open());
    CHECK(opened.empty());
    CHECK(browser.quick_look().notice() == "Restore it first to open it");
    press(XKB_KEY_o, {.ctrl = true});
    CHECK(browser.quick_look().is_open());
    CHECK(opened.empty());
    CHECK(browser.quick_look().notice() == "Restore it first to open it");
    press(XKB_KEY_c, {.ctrl = true});
    CHECK(browser.quick_look().is_open());
    CHECK(browser.quick_look().notice() == "The trash only gives back: right click, Restore");
    press(XKB_KEY_Escape);

    // Enter on an archive outside an archive enters it as a folder rather than launching an app.
    browser.go_to(work, "basic.zip");
    REQUIRE(settle());
    press(XKB_KEY_space);
    REQUIRE(browser.quick_look().is_open());
    REQUIRE(browser.quick_look().shown() == "basic.zip");
    press(XKB_KEY_Return);
    REQUIRE(settle());
    CHECK(browser.columns().focused_folder()->is_archive());
    CHECK(opened.empty());
    press(XKB_KEY_Escape);
    browser.go_to(work, "basic.zip");
    REQUIRE(settle());

    // Inside an archive: Ctrl+O / Enter extract and open only the shown file even with multiple
    // entries selected, without closing Quick Look.
    browser.go_to(archive_path, "a.txt");
    REQUIRE(settle());
    REQUIRE(browser.columns().focused_folder()->is_archive());
    browser.columns().focused_folder()->select_all();
    REQUIRE(browser.columns().focused_folder()->selected_count() > 1);
    press(XKB_KEY_space);
    REQUIRE(browser.quick_look().is_open());
    REQUIRE(browser.quick_look().shown() == "a.txt");
    press(XKB_KEY_o, {.ctrl = true});
    CHECK(browser.quick_look().is_open());
    REQUIRE(run_until(loop, [&] { return !opened.empty(); }));
    CHECK(opened == std::vector<std::string>{"a.txt"});
    CHECK(browser.quick_look().is_open());
}

TEST_CASE(
    "quick look: thumbnail rect matches sharp image size and fills area for legacy full-size") {
    const nordend::ui::Rect area{32.0F, 32.0F, 1200.0F, 800.0F};
    const auto check_same_rect = [](const nordend::ui::Rect& a, const nordend::ui::Rect& b) {
        CHECK(static_cast<double>(a.x) == doctest::Approx(static_cast<double>(b.x)));
        CHECK(static_cast<double>(a.y) == doctest::Approx(static_cast<double>(b.y)));
        CHECK(static_cast<double>(a.width) == doctest::Approx(static_cast<double>(b.width)));
        CHECK(static_cast<double>(a.height) == doctest::Approx(static_cast<double>(b.height)));
    };

    // Image smaller than area (512x256, 256x128 thumbnail): exact match at 1x and 2x scale.
    for (const float scale : {1.0F, 2.0F}) {
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(area, 512, 256, scale);
        const nordend::ui::Rect thumb =
            QuickLook::thumbnail_image_rect(area, 256, 128, 512, 256, scale);
        check_same_rect(thumb, sharp);
    }

    // Small screenshot with rounded thumbnail aspect (500x300, 256x154 thumbnail): fits inside
    // the sharp rectangle without stretching to the full area or distorting thumbnail aspect.
    {
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(area, 500, 300, 1.0F);
        const nordend::ui::Rect thumb =
            QuickLook::thumbnail_image_rect(area, 256, 154, 500, 300, 1.0F);
        CHECK(thumb.width <= sharp.width + 0.01F);
        CHECK(thumb.height <= sharp.height + 0.01F);
        CHECK(static_cast<double>(thumb.width / thumb.height) == doctest::Approx(256.0 / 154.0));
    }

    // Large photo (4000x3000, 256x192 thumbnail): fills height to match sharp image.
    {
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(area, 4000, 3000, 1.0F);
        const nordend::ui::Rect thumb =
            QuickLook::thumbnail_image_rect(area, 256, 192, 4000, 3000, 1.0F);
        check_same_rect(thumb, sharp);
    }

    // EXIF-rotated foreign cache: upright portrait thumbnail (128x256) with landscape original
    // tags (512x256) swaps the original dimensions to match the upright portrait sharp image.
    {
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(area, 256, 512, 1.0F);
        const nordend::ui::Rect thumb =
            QuickLook::thumbnail_image_rect(area, 128, 256, 512, 256, 1.0F);
        check_same_rect(thumb, sharp);
    }

    // Unknown original size, thumbnail smaller than 256 in both dimensions: original was that
    // small, so draw at its own pixels like a sharp image.
    for (const float scale : {1.0F, 2.0F}) {
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(area, 120, 80, scale);
        const nordend::ui::Rect thumb =
            QuickLook::thumbnail_image_rect(area, 120, 80, 0, 0, scale, 256);
        check_same_rect(thumb, sharp);
    }

    // Unknown original size and full-sized thumbnail (>= 256 on either side): fills area (without
    // 1/scale cap) so legacy thumbnails without dimension keys still provide instant preview.
    for (const float scale : {1.0F, 2.0F}) {
        const nordend::ui::Rect wide =
            QuickLook::thumbnail_image_rect(area, 256, 171, 0, 0, scale, 256);
        const float wide_fit = std::min(area.width / 256.0F, area.height / 171.0F);
        CHECK(static_cast<double>(wide.width) ==
              doctest::Approx(static_cast<double>(256.0F * wide_fit)));
        CHECK(static_cast<double>(wide.height) ==
              doctest::Approx(static_cast<double>(171.0F * wide_fit)));

        const nordend::ui::Rect tall =
            QuickLook::thumbnail_image_rect(area, 171, 256, 0, 0, scale, 256);
        CHECK(static_cast<double>(tall.height) ==
              doctest::Approx(static_cast<double>(area.height)));
        CHECK(static_cast<double>(tall.width) ==
              doctest::Approx(static_cast<double>(171.0F * (area.height / 256.0F))));

        const nordend::ui::Rect square =
            QuickLook::thumbnail_image_rect(area, 256, 256, 0, 0, scale, 256);
        CHECK(static_cast<double>(square.width) ==
              doctest::Approx(static_cast<double>(area.height)));
        CHECK(static_cast<double>(square.height) ==
              doctest::Approx(static_cast<double>(area.height)));
    }
}

TEST_CASE("quick look: cached thumbnails with and without original size are shown while loading") {
    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    const fs::path no_dims = work / "a_nodims.png";
    const fs::path with_dims = work / "b_dims.png";
    fs::copy_file(kData / "blocks.png", no_dims);
    fs::copy_file(kData / "blocks.png", with_dims);

    const auto cache =
        std::make_shared<nordend::thumbs::Cache>(dir.path / "thumbnails", "nordend-test");

    const auto write_cached_large = [&](const fs::path& file,
                                        const nordend::picture::PngText& extra) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(st.st_mtime)}};
        text.insert(text.end(), extra.begin(), extra.end());
        const nordend::picture::Image big{
            .width = 256,
            .height = 171,
            .rgba = std::vector<std::uint8_t>(std::size_t{256} * 171 * 4, 200)};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(big, text);
        const fs::path target = cache->path_for(file, nordend::thumbs::Size::large);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    write_cached_large(no_dims, {});
    write_cached_large(with_dims,
                       {{"Thumb::Image::Width", "480"}, {"Thumb::Image::Height", "320"}});

    // Pause sharp image loads so the cached thumbnail stage completes first.
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release = false;

    const auto mime = nordend::fs::MimeDatabase::load();
    EventLoop loop;
    WorkerPool pool{loop, 4};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 2 &&
               folder.mime_of(folder.entries()[0]) != nordend::fs::kUnknownMime &&
               folder.mime_of(folder.entries()[1]) != nordend::fs::kUnknownMime;
    }));

    QuickLook look{loop, pool, mime, cache, [] {}};

    // Declared last so its destructor unblocks worker threads before pool joins them.
    struct RestoreLoader {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release_flag;

        RestoreLoader(std::mutex& m, std::condition_variable& c, bool& r)
            : mutex{m}, cv{c}, release_flag{r} {}

        RestoreLoader(const RestoreLoader&) = delete;
        RestoreLoader& operator=(const RestoreLoader&) = delete;
        RestoreLoader(RestoreLoader&&) = delete;
        RestoreLoader& operator=(RestoreLoader&&) = delete;

        ~RestoreLoader() {
            {
                const std::scoped_lock lock{mutex};
                release_flag = true;
            }
            cv.notify_all();
            nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
                return nordend::formats::image::load(request);
            });
        }
    } restore_loader{gate_mutex, gate_cv, release};

    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& request) {
        std::unique_lock lock{gate_mutex};
        gate_cv.wait_for(lock, 2s, [&] { return release; });
        return nordend::formats::image::load(request);
    });

    const std::shared_ptr<nordend::views::Folder> folder = browser.columns().focused_folder();
    REQUIRE(folder != nullptr);

    // Legacy full-size cached thumbnail without original size is still kept for instant display.
    folder->set_cursor(0);  // a_nodims.png
    look.open(folder, QuickLook::Clock::now());
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "a_nodims.png");
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    CHECK(look.loading());
    CHECK(look.usage().pixel_bytes == std::size_t{256} * 171 * 4);

    // Cached thumbnail with known original size is also kept while loading the sharp image.
    folder->set_cursor(1);  // b_dims.png
    look.follow(folder);
    REQUIRE(look.shown() == "b_dims.png");
    REQUIRE(run_until(loop,
                      [&] { return look.usage().pixel_bytes >= std::size_t{256} * 171 * 4 * 2; }));
    CHECK(look.loading());

    // Unblock sharp loads and verify clean completion.
    {
        const std::scoped_lock lock{gate_mutex};
        release = true;
    }
    gate_cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(look.image_size() == std::optional<std::pair<std::uint32_t, std::uint32_t>>{{48, 32}});
}
