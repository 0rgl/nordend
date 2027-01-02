#include "nordend/views/quick_look.hpp"

#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <atomic>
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
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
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

    // Waits until the watcher updates an overwritten file's entry to its new size on disk.
    bool wait_file_size(std::string_view name) {
        const auto expected = static_cast<std::uint64_t>(fs::file_size(dir.path / name));
        return run_until(loop, [this, name, expected] {
            const auto& entries = browser.columns().column(0).folder().entries();
            return std::ranges::any_of(entries, [name, expected](const nordend::fs::Entry& entry) {
                return entry.name == name && entry.size == expected;
            });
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

struct LoaderGuard {
    LoaderGuard() = default;
    LoaderGuard(const LoaderGuard&) = delete;
    LoaderGuard& operator=(const LoaderGuard&) = delete;
    LoaderGuard(LoaderGuard&&) = delete;
    LoaderGuard& operator=(LoaderGuard&&) = delete;

    ~LoaderGuard() {
        nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
            return nordend::formats::image::load(request);
        });
    }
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
    REQUIRE(f.wait_file_size("notes.txt"));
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
    REQUIRE(f.wait_file_size("notes.txt"));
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
    REQUIRE(f.wait_file_size("notes.txt"));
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

    // Raw with a small embedded preview (e.g. 6000x4000 sensor, 1616x1080 preview): shown wins
    // over full so the thumbnail matches the sharp preview rectangle instead of filling the area.
    {
        const nordend::ui::Rect large_area{32.0F, 32.0F, 3800.0F, 2100.0F};
        const nordend::ui::Rect sharp = QuickLook::sharp_image_rect(large_area, 1616, 1080, 1.0F);
        const nordend::ui::Rect thumb = QuickLook::thumbnail_image_rect(
            large_area, 256, 171, 6000, 4000, 1.0F, 256, 1616, 1080);
        CHECK(thumb.width <= sharp.width + 0.01F);
        CHECK(thumb.height <= sharp.height + 0.01F);
        CHECK(static_cast<double>(thumb.width) ==
              doctest::Approx(static_cast<double>(sharp.width)).epsilon(0.01));

        // Portrait thumbnail with landscape shown dimensions swaps shown just like full.
        const nordend::ui::Rect sharp_rot =
            QuickLook::sharp_image_rect(large_area, 1080, 1616, 1.0F);
        const nordend::ui::Rect thumb_rot = QuickLook::thumbnail_image_rect(
            large_area, 171, 256, 6000, 4000, 1.0F, 256, 1616, 1080);
        CHECK(thumb_rot.width <= sharp_rot.width + 0.01F);
        CHECK(thumb_rot.height <= sharp_rot.height + 0.01F);
        CHECK(static_cast<double>(thumb_rot.height) ==
              doctest::Approx(static_cast<double>(sharp_rot.height)).epsilon(0.01));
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

TEST_CASE("quick look: image_stage chooses own, peek, held, blank or fallback") {
    using Stage = QuickLook::ImageStage;

    // Own texture always wins, even while the sharp stage is still coming or peek/held exist.
    CHECK(QuickLook::image_stage(true, true, true, true, 0ms) == Stage::own);
    CHECK(QuickLook::image_stage(true, false, false, true, 200ms) == Stage::own);
    CHECK(QuickLook::image_stage(true, false, true, false, 0ms) == Stage::own);

    // Failed or idle slot without its own texture shows the fallback icon at once.
    CHECK(QuickLook::image_stage(false, true, false, true, 0ms) == Stage::fallback);
    CHECK(QuickLook::image_stage(false, false, false, true, 50ms) == Stage::fallback);
    CHECK(QuickLook::image_stage(false, false, false, false, 0ms) == Stage::fallback);

    // While loading without own texture: prepared Thumbnails::peek beats held and blank.
    CHECK(QuickLook::image_stage(false, true, true, true, 0ms) == Stage::peek);
    CHECK(QuickLook::image_stage(false, true, true, false, 200ms) == Stage::peek);

    // Without peek, while loading with a held image: hold strictly under kHoldLimit (150 ms).
    CHECK(QuickLook::image_stage(false, false, true, true, 0ms) == Stage::held);
    CHECK(QuickLook::image_stage(false, false, true, true, 149ms) == Stage::held);
    CHECK(QuickLook::image_stage(false, false, true, true, QuickLook::kHoldLimit) == Stage::blank);
    CHECK(QuickLook::image_stage(false, false, true, true, 200ms) == Stage::blank);
    CHECK(QuickLook::image_stage(false, false, true, true, -1ms) == Stage::blank);

    // While loading without peek or held image: stay blank so the icon does not flash.
    CHECK(QuickLook::image_stage(false, false, true, false, 0ms) == Stage::blank);

    // thumbnail_size_known: known when full or shown exists, or when smaller than thumb_side in
    // both dimensions; full-size without dimension keys is uncertain.
    CHECK(QuickLook::thumbnail_size_known(256, 171, 695, 221, 0, 0, 256));
    CHECK(QuickLook::thumbnail_size_known(256, 171, 0, 0, 1616, 1080, 256));
    CHECK(QuickLook::thumbnail_size_known(200, 150, 0, 0, 0, 0, 256));
    CHECK_FALSE(QuickLook::thumbnail_size_known(256, 81, 0, 0, 0, 0, 256));
    CHECK_FALSE(QuickLook::thumbnail_size_known(81, 256, 0, 0, 0, 0, 256));
    CHECK_FALSE(QuickLook::thumbnail_size_known(512, 300, 0, 0, 0, 0, 512));

    // Uncertain thumbnails (slot or peek) wait for kHoldLimit while loading: held or blank before
    // 150 ms, own/peek at >= 150 ms (slot beats peek). Once nothing is coming, an uncertain slot
    // thumbnail is shown immediately instead of falling back to the icon; without one, fallback.
    CHECK(QuickLook::image_stage(false, false, true, true, 50ms, true, true, 50ms) == Stage::held);
    CHECK(QuickLook::image_stage(false, false, true, false, 0ms, true, true, 149ms) ==
          Stage::blank);
    CHECK(QuickLook::image_stage(false, false, true, false, 0ms, false, true, 149ms) ==
          Stage::blank);
    CHECK(QuickLook::image_stage(false, false, true, true, 150ms, true, true, 150ms) == Stage::own);
    CHECK(QuickLook::image_stage(false, false, true, false, 0ms, true, false, 150ms) == Stage::own);
    CHECK(QuickLook::image_stage(false, false, true, false, 0ms, false, true, 150ms) ==
          Stage::peek);
    CHECK(QuickLook::image_stage(false, false, true, true, 150ms, false, true, 149ms) ==
          Stage::blank);
    CHECK(QuickLook::image_stage(false, true, true, true, 0ms, true, false, 0ms) == Stage::peek);
    CHECK(QuickLook::image_stage(false, false, false, false, 0ms, true, true, 0ms) == Stage::own);
    CHECK(QuickLook::image_stage(false, false, false, true, 50ms, true, false, 50ms) == Stage::own);
    CHECK(QuickLook::image_stage(false, false, false, false, 0ms, false, true, 200ms) ==
          Stage::fallback);
}

TEST_CASE("quick look: holds the previous image while the next loads") {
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

    struct LoaderGate {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_set<std::string> blocked;
        std::unordered_set<std::string> failed;
        bool shutting_down{false};
    } gate;

    const auto block = [&](const std::string& name) {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked.insert(name);
    };
    const auto unblock = [&](const std::string& name) {
        {
            const std::scoped_lock lock{gate.mutex};
            gate.blocked.erase(name);
        }
        gate.cv.notify_all();
    };

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    const auto write_solid_png = [](const fs::path& path, std::uint32_t w, std::uint32_t h,
                                    std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        nordend::picture::Image image{.width = w, .height = h, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, {});
        std::ofstream{path, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    write_solid_png(work / "01_red.png", 200, 200, 255, 0, 0);
    write_solid_png(work / "02_green.png", 200, 200, 0, 255, 0);
    write_solid_png(work / "03_bad.png", 200, 200, 255, 255, 255);
    write_solid_png(work / "04_blue.png", 200, 200, 0, 0, 255);
    write_solid_png(work / "05_yellow.png", 200, 200, 255, 255, 0);
    std::ofstream{work / "06_notes.txt"} << "notes";

    const auto mime = nordend::fs::MimeDatabase::load();
    EventLoop loop;
    WorkerPool pool{loop, 6};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 6 &&
               std::ranges::all_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
                   return folder.mime_of(entry) != nordend::fs::kUnknownMime;
               });
    }));

    int redraws = 0;
    QuickLook look{loop, pool, mime, nullptr, [&redraws] { ++redraws; }};

    // Declared last so worker threads wake before QuickLook and WorkerPool tear down.
    struct RestoreLoader {
        LoaderGate& gate_ref;

        explicit RestoreLoader(LoaderGate& g) : gate_ref{g} {}

        RestoreLoader(const RestoreLoader&) = delete;
        RestoreLoader& operator=(const RestoreLoader&) = delete;
        RestoreLoader(RestoreLoader&&) = delete;
        RestoreLoader& operator=(RestoreLoader&&) = delete;

        ~RestoreLoader() {
            {
                const std::scoped_lock lock{gate_ref.mutex};
                gate_ref.shutting_down = true;
                gate_ref.blocked.clear();
            }
            gate_ref.cv.notify_all();
            nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
                return nordend::formats::image::load(request);
            });
        }
    } restore_loader{gate};

    {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked = {"02_green.png", "03_bad.png"};
        gate.failed = {"03_bad.png"};
    }
    nordend::picture::set_loader([&gate](const nordend::picture::LoadRequest& request) {
        const std::string name = request.path.filename().string();
        bool should_fail = false;
        {
            std::unique_lock lock{gate.mutex};
            gate.cv.wait_for(lock, 5s,
                             [&] { return gate.shutting_down || !gate.blocked.contains(name); });
            should_fail = gate.failed.contains(name);
        }
        if (should_fail) {
            nordend::picture::Loaded failed;
            failed.failure = nordend::picture::Failure::damaged;
            return failed;
        }
        return nordend::formats::image::load(request);
    });

    const std::shared_ptr<nordend::views::Folder> folder = browser.columns().focused_folder();
    REQUIRE(folder != nullptr);
    REQUIRE(folder->entries().size() == 6);
    REQUIRE(folder->entries()[0].name == "01_red.png");
    REQUIRE(folder->entries()[1].name == "02_green.png");
    REQUIRE(folder->entries()[2].name == "03_bad.png");
    REQUIRE(folder->entries()[3].name == "04_blue.png");
    REQUIRE(folder->entries()[4].name == "05_yellow.png");
    REQUIRE(folder->entries()[5].name == "06_notes.txt");

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    const auto draw_and_sample = [&](QuickLook::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
        std::array<std::uint8_t, 4> pixel{};
        // Centre of the image area (x=320, logical y=218 -> GL y = 480 - 218 = 262).
        glReadPixels(width / 2, 262, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        return pixel;
    };
    const auto is_red = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] < 15 && p[2] < 15;
    };
    const auto is_green = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] > 240 && p[2] < 15;
    };
    const auto is_yellow = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blank = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] < 15;
    };

    // Open and draw 01_red.png (past the 140 ms fade-in so animating() reflects holding only).
    const auto t0 = QuickLook::Clock::now();
    folder->set_cursor(0);
    look.open(folder, t0);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    const auto t1 = t0 + 200ms;
    CHECK(is_red(draw_and_sample(t1)));
    CHECK_FALSE(look.animating(t1));
    const std::size_t one_texture_bytes = look.usage().texture_bytes;
    REQUIRE(one_texture_bytes > 0);

    // Step to neighbour 02_green.png while still loading: previous image stays drawn via timer,
    // without keeping animating() true across frames.
    folder->set_cursor(1);
    look.follow(folder, t1);
    REQUIRE(look.shown() == "02_green.png");
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_red(draw_and_sample(t1 + 50ms)));
    CHECK_FALSE(look.animating(t1 + 50ms));

    // Once 02_green.png finishes, the new image replaces the held one and removes the timer.
    unblock("02_green.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_green(draw_and_sample(t1 + 60ms)));
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t1 + 60ms));

    // A failing image does not keep holding once its error arrives, nor when entered already
    // failed.
    const auto t2 = t1 + 100ms;
    folder->set_cursor(2);  // 03_bad.png
    look.follow(folder, t2);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_green(draw_and_sample(t2 + 20ms)));
    CHECK_FALSE(look.animating(t2 + 20ms));
    unblock("03_bad.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK_FALSE(is_green(draw_and_sample(t2 + 40ms)));
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t2 + 40ms));

    folder->set_cursor(1);  // back to 02_green.png
    look.follow(folder, t2 + 60ms);
    CHECK(is_green(draw_and_sample(t2 + 60ms)));
    folder->set_cursor(2);  // 03_bad.png already failed as a neighbour
    look.follow(folder, t2 + 80ms);
    CHECK_FALSE(look.loading());
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t2 + 80ms));
    CHECK_FALSE(is_green(draw_and_sample(t2 + 90ms)));

    // Jump past neighbours (01_red.png -> 05_yellow.png): 01_red.png and 02_green.png stay
    // retained; the one-shot 150 ms timer ends the hold and requests a redraw.
    block("05_yellow.png");
    const auto t3 = t2 + 200ms;
    folder->set_cursor(0);
    look.follow(folder, t3);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_red(draw_and_sample(t3)));

    folder->set_cursor(4);  // 05_yellow.png
    look.follow(folder, t3);
    REQUIRE(look.shown() == "05_yellow.png");
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(look.usage().texture_bytes == 2 * one_texture_bytes);
    CHECK(is_red(draw_and_sample(t3 + 50ms)));
    CHECK_FALSE(look.animating(t3 + 50ms));

    const int redraws_before = redraws;
    REQUIRE(run_until(loop, [&] { return !look.hold_pending(); }));
    CHECK(redraws > redraws_before);
    CHECK(look.usage().texture_bytes == 2 * one_texture_bytes);
    CHECK(is_blank(draw_and_sample(t3 + 50ms)));
    CHECK_FALSE(look.animating(t3 + 50ms));

    // Second jump: when 05_yellow.png arrives, it replaces the held picture and keeps the
    // retained photos in slots_.
    const auto t4 = t3 + 300ms;
    folder->set_cursor(0);
    look.follow(folder, t4);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_red(draw_and_sample(t4)));

    block("04_blue.png");
    folder->set_cursor(4);
    look.follow(folder, t4);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_red(draw_and_sample(t4 + 40ms)));
    CHECK(look.usage().texture_bytes == 2 * one_texture_bytes);

    unblock("05_yellow.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_yellow(draw_and_sample(t4 + 60ms)));
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t4 + 60ms));
    CHECK(look.usage().texture_bytes == 3 * one_texture_bytes);

    // close() drops any held and retained textures and the timer; reopening holds nothing.
    const auto t5 = t4 + 200ms;
    folder->set_cursor(3);  // 04_blue.png
    look.follow(folder, t5);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_yellow(draw_and_sample(t5 + 20ms)));
    CHECK(look.usage().texture_bytes == 3 * one_texture_bytes);

    look.close();
    CHECK(look.usage().texture_bytes == 0);
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t5 + 20ms));

    look.open(folder, t5 + 30ms);
    REQUIRE(look.loading());
    CHECK_FALSE(look.hold_pending());
    CHECK(is_blank(draw_and_sample(t5 + 80ms)));
    CHECK(is_blank(draw_and_sample(t5 + 200ms)));
    CHECK_FALSE(look.animating(t5 + 200ms));
    CHECK(look.usage().texture_bytes == 0);
    unblock("04_blue.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    // Moving to a non-image clears the held picture so a subsequent image load does not reuse it.
    const auto t6 = t5 + 300ms;
    folder->set_cursor(0);
    look.follow(folder, t6);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_red(draw_and_sample(t6)));

    block("05_yellow.png");
    folder->set_cursor(5);  // 06_notes.txt
    look.follow(folder, t6);
    CHECK(look.usage().texture_bytes == one_texture_bytes);
    CHECK_FALSE(look.hold_pending());
    CHECK_FALSE(look.animating(t6));

    folder->set_cursor(4);  // 05_yellow.png
    look.follow(folder, t6 + 10ms);
    REQUIRE(look.loading());
    CHECK_FALSE(look.hold_pending());
    CHECK(is_blank(draw_and_sample(t6 + 20ms)));
    CHECK_FALSE(look.animating(t6 + 20ms));
    unblock("05_yellow.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    // Auto-repeat across multiple slow images does not reset the 150 ms deadline from leaving
    // 01_red.png.
    look.close();
    block("02_green.png");
    const auto t7 = t6 + 300ms;
    folder->set_cursor(0);  // 01_red.png (neighbour 02_green.png blocks)
    look.open(folder, t7 - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_red(draw_and_sample(t7)));

    block("04_blue.png");
    block("05_yellow.png");
    folder->set_cursor(1);  // 02_green.png at t7
    look.follow(folder, t7);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_red(draw_and_sample(t7 + 40ms)));

    folder->set_cursor(3);  // 04_blue.png at t7 + 60 ms: keeps holding, does not extend deadline
    look.follow(folder, t7 + 60ms);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_red(draw_and_sample(t7 + 100ms)));

    folder->set_cursor(4);  // 05_yellow.png at t7 + 120 ms: expires at t7 + 150 ms (30 ms later)
    look.follow(folder, t7 + 120ms);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    CHECK(is_red(draw_and_sample(t7 + 140ms)));
    CHECK(is_blank(draw_and_sample(t7 + QuickLook::kHoldLimit)));
    CHECK_FALSE(look.hold_pending());
    CHECK(look.usage().texture_bytes == one_texture_bytes);

    unblock("02_green.png");
    unblock("04_blue.png");
    unblock("05_yellow.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    // Moving to a neighbour whose sharp pixels are already decoded in memory uploads directly on
    // the next draw without arming the hold timer.
    look.close();
    const auto t8 = t7 + 400ms;
    folder->set_cursor(0);  // 01_red.png
    look.open(folder, t8 - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(is_red(draw_and_sample(t8)));
    // Wait for neighbour 02_green.png's pre-decoded pixels (01_red.png already uploaded its RGBA).
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));

    folder->set_cursor(1);  // 02_green.png (ready pixels, no GPU texture yet)
    look.follow(folder, t8 + 10ms);
    CHECK_FALSE(look.loading());
    CHECK_FALSE(look.hold_pending());
    CHECK(is_green(draw_and_sample(t8 + 10ms)));
}

TEST_CASE(
    "quick look: uses prepared Thumbnails::peek in thumbnail rect and respects source "
    "priority") {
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

    struct LoaderGate {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_set<std::string> blocked;
        bool block_all{false};
        bool shutting_down{false};
    } gate;

    const auto block = [&](const std::string& name) {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked.insert(name);
    };
    const auto unblock = [&](const std::string& name) {
        {
            const std::scoped_lock lock{gate.mutex};
            gate.blocked.erase(name);
        }
        gate.cv.notify_all();
    };

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    const auto cache =
        std::make_shared<nordend::thumbs::Cache>(dir.path / "thumbnails", "nordend-test");

    const auto write_solid_png = [](const fs::path& path, std::uint32_t w, std::uint32_t h,
                                    std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        nordend::picture::Image image{.width = w, .height = h, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, {});
        std::ofstream{path, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    const auto write_cached_thumb = [&](const fs::path& file, nordend::thumbs::Size size,
                                        std::uint32_t tw, std::uint32_t th, std::uint32_t full_w,
                                        std::uint32_t full_h, std::uint8_t r, std::uint8_t g,
                                        std::uint8_t b) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(st.st_mtime)},
                                       {"Thumb::Image::Width", std::to_string(full_w)},
                                       {"Thumb::Image::Height", std::to_string(full_h)}};
        nordend::picture::Image image{.width = tw, .height = th, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(tw) * th * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, text);
        const fs::path target = cache->path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    const fs::path f_red = work / "01_red.png";
    const fs::path f_small = work / "02_small.png";
    const fs::path f_late = work / "03_late.png";
    const fs::path f_stages = work / "04_stages.png";
    write_solid_png(f_red, 200, 200, 255, 0, 0);
    write_solid_png(f_small, 300, 200, 0, 255, 0);
    write_solid_png(f_late, 200, 200, 0, 255, 0);
    write_solid_png(f_stages, 200, 200, 0, 255, 0);

    // Distinct thumbnail colours let us tell peek, slot thumbnail and sharp image apart.
    // 03_late.png's cached thumbnail is written later so Quick Look's thumbnail_job blocks until
    // Thumbnails uploads it.
    write_cached_thumb(f_small, nordend::thumbs::Size::large, 256, 171, 300, 200, 0, 0, 255);
    write_cached_thumb(f_stages, nordend::thumbs::Size::normal, 128, 128, 200, 200, 0, 0, 255);
    write_cached_thumb(f_stages, nordend::thumbs::Size::large, 200, 200, 200, 200, 255, 255, 0);

    const auto mime = nordend::fs::MimeDatabase::load();
    EventLoop loop;
    WorkerPool pool{loop, 6};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 4 &&
               std::ranges::all_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
                   return folder.mime_of(entry) != nordend::fs::kUnknownMime;
               });
    }));

    int thumb_arrived = 0;
    nordend::views::Thumbnails prepared{pool, cache, [&thumb_arrived] { ++thumb_arrived; }};
    QuickLook look{loop, pool, mime, cache, [] {}, &prepared};

    // Declared last so worker threads wake before QuickLook, Thumbnails and WorkerPool tear down.
    struct RestoreLoader {
        LoaderGate& gate_ref;

        explicit RestoreLoader(LoaderGate& g) : gate_ref{g} {}

        RestoreLoader(const RestoreLoader&) = delete;
        RestoreLoader& operator=(const RestoreLoader&) = delete;
        RestoreLoader(RestoreLoader&&) = delete;
        RestoreLoader& operator=(RestoreLoader&&) = delete;

        ~RestoreLoader() {
            {
                const std::scoped_lock lock{gate_ref.mutex};
                gate_ref.shutting_down = true;
                gate_ref.block_all = false;
                gate_ref.blocked.clear();
            }
            gate_ref.cv.notify_all();
            nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
                return nordend::formats::image::load(request);
            });
        }
    } restore_loader{gate};

    {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked = {"02_small.png"};
    }
    nordend::picture::set_loader([&gate](const nordend::picture::LoadRequest& request) {
        const std::string name = request.path.filename().string();
        {
            std::unique_lock lock{gate.mutex};
            gate.cv.wait_for(lock, 5s, [&] {
                return gate.shutting_down || (!gate.block_all && !gate.blocked.contains(name));
            });
        }
        return nordend::formats::image::load(request);
    });

    const std::shared_ptr<nordend::views::Folder> folder = browser.columns().focused_folder();
    REQUIRE(folder != nullptr);
    REQUIRE(folder->entries().size() == 4);

    const auto upload_prepared = [&](const fs::path& file, std::int64_t mtime,
                                     nordend::thumbs::Size size) {
        const int before = thumb_arrived;
        CHECK(prepared.get(file, mtime, size) == nullptr);
        prepared.end_frame();
        REQUIRE(run_until(loop, [&] { return thumb_arrived > before; }));
        REQUIRE(prepared.get(file, mtime, size) != nullptr);
        prepared.end_frame();
    };

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    const auto sample_at = [&](std::int32_t x, std::int32_t gl_y) {
        std::array<std::uint8_t, 4> pixel{};
        glReadPixels(x, gl_y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        return pixel;
    };
    const auto draw_frame = [&](QuickLook::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
    };
    const auto is_red = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] < 15 && p[2] < 15;
    };
    const auto is_green = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blue = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] > 240;
    };
    const auto is_yellow = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blank = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] < 15;
    };

    // Pre-upload 02_small.png (large, blue, original 300x200) and 04_stages.png (normal, blue).
    upload_prepared(f_small, folder->entries()[1].modified_ns, nordend::thumbs::Size::large);
    upload_prepared(f_stages, folder->entries()[3].modified_ns, nordend::thumbs::Size::normal);

    // 1) Opening 02_small.png draws Thumbnails::peek immediately without waiting for any job,
    // sized to the 300x200 thumbnail_image_rect (x in [170, 470], so x=100 stays blank), and does
    // not start a redundant thumbnail_job because peek is already Size::large (also on subsequent
    // follow() frames where moved == false).
    const auto t0 = QuickLook::Clock::now();
    folder->set_cursor(1);  // 02_small.png
    look.open(folder, t0);
    REQUIRE(look.loading());
    look.follow(folder, t0 + 10ms);
    draw_frame(t0 + 200ms);
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK(is_blank(sample_at(100, 262)));
    CHECK(look.usage().pixel_bytes == 0);
    CHECK(look.usage().texture_bytes == 0);
    CHECK_FALSE(look.hold_pending());

    // 2) Held picture loses to Thumbnails::peek once peek becomes available, retiring the held
    // texture and removing its timer.
    unblock("02_small.png");
    folder->set_cursor(0);  // 01_red.png
    look.follow(folder, t0 + 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(t0 + 200ms);
    CHECK(is_red(sample_at(width / 2, 262)));
    const std::size_t one_texture_bytes = look.usage().texture_bytes;
    REQUIRE(one_texture_bytes > 0);

    // Jump 01_red.png -> 03_late.png (not in prepared or cache yet): holds 01_red.png.
    block("03_late.png");
    block("04_stages.png");
    folder->set_cursor(2);  // 03_late.png
    look.follow(folder, t0 + 220ms);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    draw_frame(t0 + 240ms);
    CHECK(is_red(sample_at(width / 2, 262)));
    CHECK(look.usage().texture_bytes == one_texture_bytes);

    // Grid uploads 03_late.png into Thumbnails: peek now wins over held and releases held while
    // 01_red.png remains retained.
    write_cached_thumb(f_late, nordend::thumbs::Size::large, 200, 200, 200, 200, 0, 0, 255);
    upload_prepared(f_late, folder->entries()[2].modified_ns, nordend::thumbs::Size::large);
    draw_frame(t0 + 250ms);
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());
    CHECK(look.usage().texture_bytes == one_texture_bytes);
    unblock("03_late.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(t0 + 260ms);
    CHECK_FALSE(look.hold_pending());

    // 3) Full priority chain on 04_stages.png:
    //    Thumbnails::peek (normal, blue) -> slot thumbnail (large, yellow) -> sharp (green).
    folder->set_cursor(3);  // 04_stages.png
    look.follow(folder, t0 + 300ms);
    REQUIRE(look.loading());
    CHECK_FALSE(look.hold_pending());
    draw_frame(t0 + 300ms);
    CHECK(is_blue(sample_at(width / 2, 262)));

    // Because peek was only Size::normal, thumbnail_job fetches Size::large (yellow).
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    draw_frame(t0 + 310ms);
    CHECK(is_yellow(sample_at(width / 2, 262)));

    // Unblock sharp decode: sharp (green) beats the slot thumbnail.
    unblock("04_stages.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(t0 + 320ms);
    CHECK(is_green(sample_at(width / 2, 262)));

    // 4) Inside an archive, Thumbnails::peek is never used even if a texture exists for the same
    // synthetic path and mtime.
    look.close();
    const fs::path src_zip = fs::path{NORDEND_TEST_DATA} / "archive" / "pictures.zip";
    const fs::path probe_zip = dir.path / "probe.zip";
    fs::copy_file(src_zip, probe_zip);
    nordend::fs::forget_archive_trees();
    browser.go_to(probe_zip, "blocks.png");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    const auto probe_folder = browser.columns().focused_folder();
    REQUIRE(probe_folder != nullptr);
    REQUIRE(probe_folder->is_archive());
    REQUIRE(probe_folder->cursor_entry() != nullptr);
    const std::int64_t arch_mtime = probe_folder->cursor_entry()->modified_ns;

    // Seed Thumbnails with a ready texture at the exact path work/pictures.zip/blocks.png.
    const fs::path fake_archive_dir = work / "pictures.zip";
    fs::create_directories(fake_archive_dir);
    const fs::path fake_member = fake_archive_dir / "blocks.png";
    write_solid_png(fake_member, 200, 200, 0, 0, 255);
    write_cached_thumb(fake_member, nordend::thumbs::Size::large, 200, 200, 200, 200, 0, 0, 255);
    upload_prepared(fake_member, arch_mtime, nordend::thumbs::Size::large);
    REQUIRE(prepared.peek(fake_member, arch_mtime).has_value());

    // Replace the directory with the real pictures.zip archive and open it.
    fs::remove_all(fake_archive_dir);
    fs::copy_file(src_zip, fake_archive_dir);
    nordend::fs::forget_archive_trees();
    browser.go_to(fake_archive_dir, "blocks.png");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    const auto archive_folder = browser.columns().focused_folder();
    REQUIRE(archive_folder != nullptr);
    REQUIRE(archive_folder->is_archive());
    REQUIRE(archive_folder->cursor_entry() != nullptr);
    REQUIRE(archive_folder->path_of(*archive_folder->cursor_entry()) == fake_member);
    REQUIRE(archive_folder->cursor_entry()->modified_ns == arch_mtime);
    REQUIRE(prepared.peek(fake_member, arch_mtime).has_value());

    {
        const std::scoped_lock lock{gate.mutex};
        gate.block_all = true;
    }
    const auto t_arch = QuickLook::Clock::now();
    look.open(archive_folder, t_arch);
    REQUIRE(look.loading());
    draw_frame(t_arch + 200ms);
    CHECK(is_blank(sample_at(width / 2, 262)));

    {
        const std::scoped_lock lock{gate.mutex};
        gate.block_all = false;
    }
    gate.cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
}

TEST_CASE(
    "quick look: ignores legacy normal peek without dimensions and sizes raw thumbnails from "
    "shown") {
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

    struct LoaderGate {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_set<std::string> blocked;
        bool shutting_down{false};
    } gate;

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    const auto cache =
        std::make_shared<nordend::thumbs::Cache>(dir.path / "thumbnails", "nordend-test");

    const auto write_solid_png = [](const fs::path& path, std::uint32_t w, std::uint32_t h,
                                    std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        nordend::picture::Image image{.width = w, .height = h, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, {});
        std::ofstream{path, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    const auto write_cached_thumb = [&](const fs::path& file, nordend::thumbs::Size size,
                                        std::uint32_t tw, std::uint32_t th,
                                        const nordend::picture::PngText& extra, std::uint8_t r,
                                        std::uint8_t g, std::uint8_t b) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(st.st_mtime)}};
        text.insert(text.end(), extra.begin(), extra.end());
        nordend::picture::Image image{.width = tw, .height = th, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(tw) * th * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, text);
        const fs::path target = cache->path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    const fs::path f_red = work / "01_red.png";
    const fs::path f_legacy_normal = work / "02_legacy_normal.png";
    const fs::path f_legacy_large = work / "03_legacy_large.png";
    const fs::path f_raw_shown = work / "04_raw_shown.png";
    write_solid_png(f_red, 200, 200, 255, 0, 0);
    write_solid_png(f_legacy_normal, 200, 150, 0, 255, 0);
    write_solid_png(f_legacy_large, 200, 150, 0, 255, 0);
    write_solid_png(f_raw_shown, 300, 200, 0, 255, 0);

    // 02: legacy normal (128x96, blue) without dimension keys; large cache entry is yellow.
    write_cached_thumb(f_legacy_normal, nordend::thumbs::Size::normal, 128, 96, {}, 0, 0, 255);
    write_cached_thumb(f_legacy_normal, nordend::thumbs::Size::large, 200, 150, {}, 255, 255, 0);
    // 03: legacy large (256x192, blue) without dimension keys: still usable as peek.
    write_cached_thumb(f_legacy_large, nordend::thumbs::Size::large, 256, 192, {}, 0, 0, 255);
    // 04: raw with 6000x4000 full and 300x200 shown (normal, blue): peek uses shown, not full.
    write_cached_thumb(f_raw_shown, nordend::thumbs::Size::normal, 128, 85,
                       {{"Thumb::Image::Width", "6000"},
                        {"Thumb::Image::Height", "4000"},
                        {"X-Nordend::Image::Width", "300"},
                        {"X-Nordend::Image::Height", "200"}},
                       0, 0, 255);

    const auto mime = nordend::fs::MimeDatabase::load();
    EventLoop loop;
    WorkerPool pool{loop, 6};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 4 &&
               std::ranges::all_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
                   return folder.mime_of(entry) != nordend::fs::kUnknownMime;
               });
    }));

    int thumb_arrived = 0;
    nordend::views::Thumbnails prepared{pool, cache, [&thumb_arrived] { ++thumb_arrived; }};
    QuickLook look{loop, pool, mime, cache, [] {}, &prepared};

    struct RestoreLoader {
        LoaderGate& gate_ref;

        explicit RestoreLoader(LoaderGate& g) : gate_ref{g} {}

        RestoreLoader(const RestoreLoader&) = delete;
        RestoreLoader& operator=(const RestoreLoader&) = delete;
        RestoreLoader(RestoreLoader&&) = delete;
        RestoreLoader& operator=(RestoreLoader&&) = delete;

        ~RestoreLoader() {
            {
                const std::scoped_lock lock{gate_ref.mutex};
                gate_ref.shutting_down = true;
                gate_ref.blocked.clear();
            }
            gate_ref.cv.notify_all();
            nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
                return nordend::formats::image::load(request);
            });
        }
    } restore_loader{gate};

    {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked = {"02_legacy_normal.png", "03_legacy_large.png", "04_raw_shown.png"};
    }
    nordend::picture::set_loader([&gate](const nordend::picture::LoadRequest& request) {
        const std::string name = request.path.filename().string();
        {
            std::unique_lock lock{gate.mutex};
            gate.cv.wait_for(lock, 5s,
                             [&] { return gate.shutting_down || !gate.blocked.contains(name); });
        }
        return nordend::formats::image::load(request);
    });

    const std::shared_ptr<nordend::views::Folder> folder = browser.columns().focused_folder();
    REQUIRE(folder != nullptr);
    REQUIRE(folder->entries().size() == 4);

    const auto upload_prepared = [&](const fs::path& file, std::int64_t mtime,
                                     nordend::thumbs::Size size) {
        const int before = thumb_arrived;
        CHECK(prepared.get(file, mtime, size) == nullptr);
        prepared.end_frame();
        REQUIRE(run_until(loop, [&] { return thumb_arrived > before; }));
        REQUIRE(prepared.get(file, mtime, size) != nullptr);
        prepared.end_frame();
    };
    upload_prepared(f_legacy_normal, folder->entries()[1].modified_ns,
                    nordend::thumbs::Size::normal);
    upload_prepared(f_legacy_large, folder->entries()[2].modified_ns, nordend::thumbs::Size::large);
    upload_prepared(f_raw_shown, folder->entries()[3].modified_ns, nordend::thumbs::Size::normal);

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    const auto sample_at = [&](std::int32_t x, std::int32_t gl_y) {
        std::array<std::uint8_t, 4> pixel{};
        glReadPixels(x, gl_y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        return pixel;
    };
    const auto draw_frame = [&](QuickLook::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
    };
    const auto is_red = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] < 15 && p[2] < 15;
    };
    const auto is_blue = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] > 240;
    };
    const auto is_yellow = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blank = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] < 15;
    };

    // Show 01_red.png first (draw twice in steady state to exercise the own-stage fast path).
    const auto t0 = QuickLook::Clock::now();
    folder->set_cursor(0);
    look.open(folder, t0);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(t0 + 200ms);
    draw_frame(t0 + 210ms);
    CHECK(is_red(sample_at(width / 2, 262)));

    // Step to 02_legacy_normal.png: normal peek without full/shown is ignored, so the previous
    // red image is held and Quick Look fetches its own large thumbnail (yellow).
    folder->set_cursor(1);
    look.follow(folder, t0 + 220ms);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    draw_frame(t0 + 230ms);
    CHECK(is_red(sample_at(width / 2, 262)));

    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    draw_frame(t0 + 240ms);
    CHECK(is_yellow(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // Step to 03_legacy_large.png: full-size large peek without dimension keys is uncertain, so
    // it holds the previous image (yellow) for kHoldLimit before falling back to the blue peek.
    folder->set_cursor(2);
    look.follow(folder, t0 + 250ms);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    draw_frame(t0 + 250ms);
    CHECK(is_yellow(sample_at(width / 2, 262)));
    draw_frame(t0 + 250ms + QuickLook::kHoldLimit);
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // Step to 04_raw_shown.png: normal peek with X-Nordend::Image::Width/Height (300x200) is
    // accepted and sized to 300x200 (x in [170, 470], leaving x=100 blank instead of filling
    // the area for the 6000x4000 sensor).
    folder->set_cursor(3);
    look.follow(folder, t0 + 450ms);
    REQUIRE(look.loading());
    CHECK_FALSE(look.hold_pending());
    draw_frame(t0 + 450ms);
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK(is_blank(sample_at(100, 262)));

    {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked.clear();
    }
    gate.cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
}

TEST_CASE("quick look: delays uncertain thumbnails until kHoldLimit") {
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

    struct LoaderGate {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_set<std::string> blocked;
        std::unordered_set<std::string> fail_too_large;
        int waiting{0};
        bool shutting_down{false};
    } gate;

    const auto block = [&](const std::string& name) {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked.insert(name);
    };
    const auto unblock = [&](const std::string& name) {
        {
            const std::scoped_lock lock{gate.mutex};
            gate.blocked.erase(name);
        }
        gate.cv.notify_all();
    };

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    const auto cache =
        std::make_shared<nordend::thumbs::Cache>(dir.path / "thumbnails", "nordend-test");

    const auto write_solid_png = [](const fs::path& path, std::uint32_t w, std::uint32_t h,
                                    std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        nordend::picture::Image image{.width = w, .height = h, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, {});
        std::ofstream{path, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    const auto write_foreign_thumb = [&](const fs::path& file, nordend::thumbs::Size size,
                                         std::uint32_t tw, std::uint32_t th,
                                         const nordend::picture::PngText& extra, std::uint8_t r,
                                         std::uint8_t g, std::uint8_t b) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(st.st_mtime)},
                                       {"Software", "GNOME::ThumbnailFactory"}};
        text.insert(text.end(), extra.begin(), extra.end());
        nordend::picture::Image image{.width = tw, .height = th, .rgba = {}};
        image.rgba.resize(static_cast<std::size_t>(tw) * th * 4);
        for (std::size_t i = 0; i < image.rgba.size(); i += 4) {
            image.rgba[i] = r;
            image.rgba[i + 1] = g;
            image.rgba[i + 2] = b;
            image.rgba[i + 3] = 255;
        }
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(image, text);
        const fs::path target = cache->path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    const fs::path f_red = work / "01_red.png";
    const fs::path f_uncertain_slot = work / "02_uncertain_slot.png";
    const fs::path f_uncertain_peek = work / "03_uncertain_peek.png";
    const fs::path f_certain = work / "04_certain.png";
    write_solid_png(f_red, 200, 200, 255, 0, 0);
    write_solid_png(f_uncertain_slot, 300, 100, 0, 255, 0);
    write_solid_png(f_uncertain_peek, 300, 100, 0, 255, 0);
    write_solid_png(f_certain, 300, 100, 0, 255, 0);

    // 02: foreign full-size large thumbnail (256x85, yellow) without dimensions -> uncertain slot.
    write_foreign_thumb(f_uncertain_slot, nordend::thumbs::Size::large, 256, 85, {}, 255, 255, 0);
    // 03: foreign full-size large thumbnail (256x85, blue) without dimensions -> uncertain peek.
    write_foreign_thumb(f_uncertain_peek, nordend::thumbs::Size::large, 256, 85, {}, 0, 0, 255);
    // 04: foreign full-size large thumbnail (256x85, blue) WITH dimensions -> certain peek.
    write_foreign_thumb(f_certain, nordend::thumbs::Size::large, 256, 85,
                        {{"Thumb::Image::Width", "300"}, {"Thumb::Image::Height", "100"}}, 0, 0,
                        255);

    const auto mime = nordend::fs::MimeDatabase::load();
    EventLoop loop;
    WorkerPool pool{loop, 6};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 4 &&
               std::ranges::all_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
                   return folder.mime_of(entry) != nordend::fs::kUnknownMime;
               });
    }));

    int thumb_arrived = 0;
    nordend::views::Thumbnails prepared{pool, cache, [&thumb_arrived] { ++thumb_arrived; }};
    int redraws = 0;
    QuickLook look{loop, pool, mime, cache, [&redraws] { ++redraws; }, &prepared};

    struct RestoreLoader {
        LoaderGate& gate_ref;

        explicit RestoreLoader(LoaderGate& g) : gate_ref{g} {}

        RestoreLoader(const RestoreLoader&) = delete;
        RestoreLoader& operator=(const RestoreLoader&) = delete;
        RestoreLoader(RestoreLoader&&) = delete;
        RestoreLoader& operator=(RestoreLoader&&) = delete;

        ~RestoreLoader() {
            {
                const std::scoped_lock lock{gate_ref.mutex};
                gate_ref.shutting_down = true;
                gate_ref.blocked.clear();
            }
            gate_ref.cv.notify_all();
            nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
                return nordend::formats::image::load(request);
            });
        }
    } restore_loader{gate};

    {
        const std::scoped_lock lock{gate.mutex};
        gate.blocked = {"01_red.png", "02_uncertain_slot.png", "03_uncertain_peek.png",
                        "04_certain.png"};
    }
    nordend::picture::set_loader([&gate](const nordend::picture::LoadRequest& request) {
        const std::string name = request.path.filename().string();
        bool should_fail = false;
        {
            std::unique_lock lock{gate.mutex};
            ++gate.waiting;
            gate.cv.wait_for(lock, 5s, [&] {
                return gate.shutting_down || (request.stopped && request.stopped()) ||
                       !gate.blocked.contains(name);
            });
            --gate.waiting;
            should_fail = gate.fail_too_large.contains(name);
        }
        gate.cv.notify_all();
        if (request.stopped && request.stopped()) {
            return nordend::picture::Loaded{};
        }
        if (should_fail) {
            nordend::picture::Loaded failed;
            failed.failure = nordend::picture::Failure::too_large;
            failed.detail = "too large";
            return failed;
        }
        return nordend::formats::image::load(request);
    });
    const auto close_and_drain = [&] {
        look.close();
        std::unique_lock lock{gate.mutex};
        gate.cv.notify_all();
        gate.cv.wait_for(lock, 5s, [&] { return gate.waiting == 0; });
    };

    const std::shared_ptr<nordend::views::Folder> folder = browser.columns().focused_folder();
    REQUIRE(folder != nullptr);
    REQUIRE(folder->entries().size() == 4);

    const auto upload_prepared = [&](const fs::path& file, std::int64_t mtime,
                                     nordend::thumbs::Size size) {
        const int before = thumb_arrived;
        CHECK(prepared.get(file, mtime, size) == nullptr);
        prepared.end_frame();
        REQUIRE(run_until(loop, [&] { return thumb_arrived > before; }));
        REQUIRE(prepared.get(file, mtime, size) != nullptr);
        prepared.end_frame();
    };
    upload_prepared(f_uncertain_peek, folder->entries()[2].modified_ns,
                    nordend::thumbs::Size::large);
    upload_prepared(f_certain, folder->entries()[3].modified_ns, nordend::thumbs::Size::large);

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    const auto sample_at = [&](std::int32_t x, std::int32_t gl_y) {
        std::array<std::uint8_t, 4> pixel{};
        glReadPixels(x, gl_y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        return pixel;
    };
    const auto draw_frame = [&](QuickLook::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
    };
    const auto is_red = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] < 15 && p[2] < 15;
    };
    const auto is_green = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blue = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] > 240;
    };
    const auto is_yellow = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] > 240 && p[1] > 240 && p[2] < 15;
    };
    const auto is_blank = [](const std::array<std::uint8_t, 4>& p) {
        return p[0] < 15 && p[1] < 15 && p[2] < 15;
    };

    // 1) Opening Quick Look on a file with an uncertain slot thumbnail stays blank until
    // kHoldLimit; the one-shot timer fires redraw_() and then the thumbnail draws.
    folder->set_cursor(1);  // 02_uncertain_slot.png
    const auto t_open_slot = QuickLook::Clock::now();
    look.open(folder, t_open_slot);
    REQUIRE(look.loading());
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    draw_frame(t_open_slot);
    CHECK(is_blank(sample_at(width / 2, 262)));
    CHECK(look.hold_pending());

    const int redraws_before_slot = redraws;
    REQUIRE(run_until(loop, [&] { return !look.hold_pending(); }));
    CHECK(redraws > redraws_before_slot);
    draw_frame(QuickLook::Clock::now());
    CHECK(is_yellow(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // 2) Opening on a file with an uncertain peek stays blank until kHoldLimit, then draws peek;
    // closing while waiting cancels the timer.
    close_and_drain();
    folder->set_cursor(2);  // 03_uncertain_peek.png
    const auto t_open_peek = QuickLook::Clock::now();
    look.open(folder, t_open_peek);
    REQUIRE(look.loading());
    draw_frame(t_open_peek);
    CHECK(is_blank(sample_at(width / 2, 262)));
    CHECK(look.hold_pending());
    close_and_drain();
    CHECK_FALSE(look.hold_pending());

    const auto t_open_peek2 = QuickLook::Clock::now();
    look.open(folder, t_open_peek2);
    REQUIRE(look.loading());
    draw_frame(t_open_peek2);
    CHECK(is_blank(sample_at(width / 2, 262)));
    CHECK(look.hold_pending());
    const int redraws_before_peek = redraws;
    REQUIRE(run_until(loop, [&] { return !look.hold_pending(); }));
    CHECK(redraws > redraws_before_peek);
    draw_frame(QuickLook::Clock::now());
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // 3a) Stepping from a sharp image (red) to a neighbour slot whose uncertain thumbnail is
    // already uploaded holds red without drawing the yellow uncertain thumbnail, and cancels the
    // timer once sharp (green) arrives.
    close_and_drain();
    folder->set_cursor(1);  // 02_uncertain_slot.png: pre-load its uncertain slot thumbnail
    look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(look.loading());
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_yellow(sample_at(width / 2, 262)));

    unblock("01_red.png");
    folder->set_cursor(0);  // 01_red.png (keeps 02_uncertain_slot.png as neighbour with its thumb)
    look.follow(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_red(sample_at(width / 2, 262)));

    folder->set_cursor(1);  // 02_uncertain_slot.png (uncertain thumbnail already in slot)
    const auto t_step_ready = QuickLook::Clock::now();
    look.follow(folder, t_step_ready);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    draw_frame(t_step_ready);
    CHECK(is_red(sample_at(width / 2, 262)));  // held red, not yellow uncertain thumbnail

    unblock("02_uncertain_slot.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_green(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // 3b) Stepping into a cold slot where the uncertain thumbnail arrives asynchronously after
    // follow(): track real elapsed time with Clock::now() so the assertion matches the real
    // hold_timer_ even under heavy load.
    block("02_uncertain_slot.png");
    close_and_drain();
    folder->set_cursor(0);  // 01_red.png
    look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_red(sample_at(width / 2, 262)));

    folder->set_cursor(1);  // 02_uncertain_slot.png
    const auto t_step_cold = QuickLook::Clock::now();
    look.follow(folder, t_step_cold);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    draw_frame(t_step_cold);
    CHECK(is_red(sample_at(width / 2, 262)));

    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    const auto t_arrived = QuickLook::Clock::now();
    draw_frame(t_arrived);
    if (t_arrived - t_step_cold < QuickLook::kHoldLimit) {
        CHECK(is_red(sample_at(width / 2, 262)));  // held red, not yellow uncertain thumbnail
        CHECK(look.hold_pending());
    } else {
        CHECK(is_yellow(sample_at(width / 2, 262)));  // hold expired while thumbnail loaded
        CHECK_FALSE(look.hold_pending());
    }

    unblock("02_uncertain_slot.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_green(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    // 4) Stepping to a certain thumbnail (04_certain.png, with dimensions) draws immediately at
    // 0 ms without holding or arming the timer.
    block("02_uncertain_slot.png");
    folder->set_cursor(3);  // 04_certain.png
    const auto t_certain = QuickLook::Clock::now();
    look.follow(folder, t_certain);
    REQUIRE(look.loading());
    CHECK_FALSE(look.hold_pending());
    draw_frame(t_certain);
    CHECK(is_blue(sample_at(width / 2, 262)));
    CHECK(is_blank(sample_at(100, 262)));

    // 5) Load failure with an uncertain slot thumbnail shows that thumbnail immediately without
    // leaving hold_pending armed, both when the failure arrives and when revisiting the slot.
    close_and_drain();
    {
        const std::scoped_lock lock{gate.mutex};
        gate.fail_too_large.insert("02_uncertain_slot.png");
    }
    folder->set_cursor(0);  // 01_red.png
    look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(QuickLook::Clock::now());
    CHECK(is_red(sample_at(width / 2, 262)));

    folder->set_cursor(1);  // 02_uncertain_slot.png (fails with too_large, has yellow thumb)
    const auto t_fail = QuickLook::Clock::now();
    look.follow(folder, t_fail);
    REQUIRE(look.loading());
    CHECK(look.hold_pending());
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes > 0; }));
    unblock("02_uncertain_slot.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_frame(t_fail);
    CHECK(is_yellow(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    folder->set_cursor(0);  // back to 01_red.png, then revisit the failed slot
    look.follow(folder, QuickLook::Clock::now());
    draw_frame(QuickLook::Clock::now());
    CHECK(is_red(sample_at(width / 2, 262)));

    folder->set_cursor(1);
    const auto t_revisit = QuickLook::Clock::now();
    look.follow(folder, t_revisit);
    CHECK_FALSE(look.loading());
    CHECK_FALSE(look.hold_pending());
    draw_frame(t_revisit);
    CHECK(is_yellow(sample_at(width / 2, 262)));
    CHECK_FALSE(look.hold_pending());

    close_and_drain();
    {
        const std::scoped_lock lock{gate.mutex};
        gate.fail_too_large.clear();
    }
    unblock("02_uncertain_slot.png");
    unblock("03_uncertain_peek.png");
    unblock("04_certain.png");
}

TEST_CASE(
    "quick look: video uses cached large thumbnail and falls back to info card without writing") {
    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    const fs::path cache_root = dir.path / "thumbnails";
    const fs::path mime_dir = dir.path / "mime";
    fs::create_directories(work);
    fs::create_directories(mime_dir);
    std::ofstream{mime_dir / "aliases"} << "video/x-matroska video/matroska\n";
    std::ofstream{mime_dir / "globs2"} << "50:video/mp4:*.mp4\n"
                                       << "50:video/matroska:*.mkv\n"
                                       << "50:audio/mpeg:*.mp3\n";

    const fs::path with_thumb = work / "01_clip.mp4";
    const fs::path audio_file = work / "02_track.mp3";
    const fs::path no_thumb = work / "03_empty_cache.mkv";
    std::ofstream{with_thumb, std::ios::binary} << "video data";
    std::ofstream{audio_file, std::ios::binary} << "audio data";
    std::ofstream{no_thumb, std::ios::binary} << "video data";

    const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_root, "nordend-test");
    const auto write_foreign_thumb = [&](const fs::path& file, nordend::thumbs::Size size,
                                         std::uint32_t width, std::uint32_t height) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::Image img{.width = width, .height = height, .rgba = {}};
        img.rgba.resize(std::size_t{width} * height * 4);
        for (std::size_t i = 0; i < img.rgba.size(); i += 4) {
            img.rgba[i + 0] = 0;
            img.rgba[i + 1] = 0;
            img.rgba[i + 2] = 255;
            img.rgba[i + 3] = 255;
        }
        const nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file)},
                                             {"Thumb::MTime", std::to_string(st.st_mtime)},
                                             {"Software", "GNOME::ThumbnailFactory"},
                                             {"Thumb::Image::Width", "1920"},
                                             {"Thumb::Image::Height", "1080"}};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache->path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    write_foreign_thumb(with_thumb, nordend::thumbs::Size::large, 256, 144);
    // Audio file has a cached PNG too, which Quick Look must ignore.
    write_foreign_thumb(audio_file, nordend::thumbs::Size::large, 256, 144);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load({mime_dir});
    auto folder = std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, work, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    QuickLook look{loop, pool, mime, cache, [] {}};

    // 1) Video with a cached large thumbnail loads its pixels (and metadata as before).
    folder->set_cursor(0);  // 01_clip.mp4
    look.open(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(look.usage().pixel_bytes == std::size_t{256} * 144 * 4);
    REQUIRE(look.content() != nullptr);
    CHECK(std::get_if<nordend::preview::Info>(look.content()) != nullptr);

    // 2) Audio file never reads the thumbnail cache.
    folder->set_cursor(1);  // 02_track.mp3
    look.follow(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(std::get_if<nordend::preview::Info>(look.content()) != nullptr);

    // 3) Video without a cached thumbnail keeps the info card and writes nothing to the cache.
    folder->set_cursor(2);  // 03_empty_cache.mkv (neighbour is audio only)
    look.follow(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    CHECK(look.usage().pixel_bytes == 0);
    CHECK(look.usage().texture_bytes == 0);
    REQUIRE(look.content() != nullptr);
    CHECK(std::get_if<nordend::preview::Info>(look.content()) != nullptr);
    CHECK_FALSE(fs::exists(cache_root / "fail"));
    CHECK_FALSE(fs::exists(cache->path_for(no_thumb, nordend::thumbs::Size::large)));

    // 4) With offscreen OpenGL, drawing the cached video uploads its thumbnail texture (mipmaps
    // included in Texture::bytes()) and caps magnification at 2x physical pixels.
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
    // Constructed after gl so its textures are released before ~Offscreen() destroys the context.
    QuickLook gl_look{loop, pool, mime, cache, [] {}};
    folder->set_cursor(0);  // 01_clip.mp4
    gl_look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(run_until(loop, [&] { return !gl_look.loading(); }));
    renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
    gl_look.draw(renderer, {0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height)},
                 nordend::theme::Palette{}, icons, QuickLook::Clock::now());
    renderer.end_frame();
    // ui::Texture::bytes() counts mipmaps (width * height * 4 * 4 / 3).
    CHECK(gl_look.usage().texture_bytes == std::size_t{256} * 144 * 4 * 4 / 3);
    CHECK(gl_look.usage().pixel_bytes == 0);
    // Area is 936x592 centered around y=328 (GL y=372). At 2x cap, 256x144 draws 512x288
    // (x in [244, 756]), not stretched across the whole area (x in [32, 968]).
    std::array<std::uint8_t, 4> center{};
    std::array<std::uint8_t, 4> outside{};
    glReadPixels(width / 2, 372, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center.data());
    glReadPixels(120, 372, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, outside.data());
    CHECK(center[0] < 15);
    CHECK(center[1] < 15);
    CHECK(center[2] > 240);
    CHECK(outside[2] < 30);
}

TEST_CASE("quick look: video_thumbnail_rect caps magnification at 2x physical pixels") {
    const nordend::ui::Rect big{32.0F, 32.0F, 1200.0F, 800.0F};
    // 1x display: 256x144 caps at 512x288 logical (512x288 physical = 2x), centered in big.
    const nordend::ui::Rect at_1x = QuickLook::video_thumbnail_rect(big, 256, 144, 1.0F);
    CHECK(static_cast<double>(at_1x.width) == doctest::Approx(512.0));
    CHECK(static_cast<double>(at_1x.height) == doctest::Approx(288.0));
    CHECK(static_cast<double>(at_1x.x) == doctest::Approx(32.0 + ((1200.0 - 512.0) / 2.0)));
    CHECK(static_cast<double>(at_1x.y) == doctest::Approx(32.0 + ((800.0 - 288.0) / 2.0)));

    // 2x HiDPI display: 256x144 caps at 256x144 logical (512x288 physical = 2x).
    const nordend::ui::Rect at_2x = QuickLook::video_thumbnail_rect(big, 256, 144, 2.0F);
    CHECK(static_cast<double>(at_2x.width) == doctest::Approx(256.0));
    CHECK(static_cast<double>(at_2x.height) == doctest::Approx(144.0));

    // Fractional scale (1.5x): physical dimensions are still exactly 2x the thumbnail's pixels.
    const nordend::ui::Rect at_15x = QuickLook::video_thumbnail_rect(big, 256, 144, 1.5F);
    CHECK(static_cast<double>(at_15x.width) * 1.5 == doctest::Approx(512.0));
    CHECK(static_cast<double>(at_15x.height) * 1.5 == doctest::Approx(288.0));

    // Smaller area than 2x fits inside area while keeping aspect ratio.
    const nordend::ui::Rect tight{0.0F, 0.0F, 400.0F, 300.0F};
    const nordend::ui::Rect fitted = QuickLook::video_thumbnail_rect(tight, 256, 144, 1.0F);
    CHECK(static_cast<double>(fitted.width) == doctest::Approx(400.0));
    CHECK(static_cast<double>(fitted.height) == doctest::Approx(225.0));

    // Thumbnail larger than area scales down to fit.
    const nordend::ui::Rect shrunk = QuickLook::video_thumbnail_rect(tight, 1024, 576, 1.0F);
    CHECK(static_cast<double>(shrunk.width) == doctest::Approx(400.0));
    CHECK(static_cast<double>(shrunk.height) == doctest::Approx(225.0));

    // Invalid inputs yield an empty rectangle.
    CHECK(QuickLook::video_thumbnail_rect({}, 256, 144, 1.0F).empty());
    CHECK(QuickLook::video_thumbnail_rect(big, 0, 144, 1.0F).empty());
    CHECK(QuickLook::video_thumbnail_rect(big, 256, 0, 1.0F).empty());
    CHECK(QuickLook::video_thumbnail_rect(big, 256, 144, 0.0F).empty());
}

TEST_CASE("quick look: refused texture upload draws fallback and does not retry every frame") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 480;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    fs::copy_file(kData / "blocks.png", dir.path / "bad.png");

    std::atomic<int> calls{0};
    const LoaderGuard restore_loader;

    nordend::picture::set_loader([&calls](const nordend::picture::LoadRequest& /*request*/) {
        ++calls;
        nordend::picture::Loaded loaded;
        // Truncated pixel buffer: width * height * 4 is 4096, buffer has 4 bytes.
        loaded.image.width = 32;
        loaded.image.height = 32;
        loaded.image.rgba = {255, 0, 0, 255};
        loaded.full_width = 32;
        loaded.full_height = 32;
        return loaded;
    });

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    auto folder =
        std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, dir.path, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, nullptr, [] {}};
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    for (int frame = 0; frame < 4; ++frame) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, QuickLook::Clock::now());
        renderer.end_frame();
        CHECK(look.usage().texture_bytes == 0);
        CHECK(look.usage().pixel_bytes == 0);
    }
    CHECK(calls.load() == 1);
    std::array<std::uint8_t, 4> center{};
    glReadPixels(width / 2, height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center.data());
    const bool drew_red_image = center[0] > 240 && center[1] < 15 && center[2] < 15;
    CHECK_FALSE(drew_red_image);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: oversized image is downscaled on a worker before GPU upload") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 480;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    const std::uint32_t max_side = nordend::ui::Texture::max_size();
    REQUIRE(max_side > 0);
    if (max_side > 65536U) {
        return;
    }

    nordend::test::TempDir dir;
    fs::copy_file(kData / "blocks.png", dir.path / "wide.png");

    std::atomic<std::uint32_t> seen_max_width{0};
    std::atomic<std::uint32_t> seen_max_height{0};
    const LoaderGuard restore_loader;

    nordend::picture::set_loader([max_side, &seen_max_width,
                                  &seen_max_height](const nordend::picture::LoadRequest& req) {
        seen_max_width.store(req.max_width);
        seen_max_height.store(req.max_height);
        nordend::picture::Loaded loaded;
        // Even when a loader ignores max_width, the worker downscales before upload.
        loaded.image.width = max_side + 64;
        loaded.image.height = 4;
        loaded.image.rgba.assign(std::size_t{loaded.image.width} * loaded.image.height * 4, 220);
        loaded.full_width = loaded.image.width;
        loaded.full_height = loaded.image.height;
        return loaded;
    });

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    auto folder =
        std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, dir.path, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, nullptr, [] {}};
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now() - 200ms);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    CHECK(seen_max_width.load() <= max_side);
    CHECK(seen_max_height.load() <= max_side);

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
    look.draw(renderer, bounds, nordend::theme::Palette{}, icons, QuickLook::Clock::now());
    renderer.end_frame();
    CHECK(look.usage().texture_bytes > 0);
    CHECK(look.usage().pixel_bytes == 0);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: refused thumbnail texture upload falls back cleanly without retrying") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 480;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directories(work);
    fs::copy_file(kData / "blocks.png", work / "bad_thumb.png");

    std::atomic<int> thumb_calls{0};
    std::atomic<int> other_type{0};  // asked for without the file's type
    std::atomic<int> sharp_calls{0};
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release_sharp = false;

    struct GateGuard {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release;

        GateGuard(std::mutex& m, std::condition_variable& c, bool& r)
            : mutex{m}, cv{c}, release{r} {}

        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
        GateGuard(GateGuard&&) = delete;
        GateGuard& operator=(GateGuard&&) = delete;

        ~GateGuard() {
            {
                const std::scoped_lock lock{mutex};
                release = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;

    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        nordend::picture::Loaded loaded;
        other_type += req.mime == "image/png" ? 0 : 1;
        if (req.max_width <= 256) {
            ++thumb_calls;
            // Truncated thumbnail buffer: 16x16 expects 1024 bytes, buffer has 4.
            loaded.image.width = 16;
            loaded.image.height = 16;
            loaded.image.rgba = {255, 0, 0, 255};
            loaded.full_width = 16;
            loaded.full_height = 16;
        } else {
            ++sharp_calls;
            std::unique_lock lock{gate_mutex};
            gate_cv.wait_for(lock, 5s, [&] { return release_sharp; });
            loaded.failure = nordend::picture::Failure::too_large;
        }
        return loaded;
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::array<fs::path, 1> skipped{work};
    cache->set_skipped(skipped);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    auto folder = std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, work, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, cache, [] {}};
    const GateGuard release_on_exit{gate_mutex, gate_cv, release_sharp};
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now() - 200ms);
    // Wait until the malformed thumbnail pixels arrive before releasing the sharp job.
    REQUIRE(run_until(loop, [&] { return look.usage().pixel_bytes == 4; }));

    const nordend::ui::Rect bounds{0.0F, 0.0F, static_cast<float>(width),
                                   static_cast<float>(height)};
    const nordend::theme::Palette palette{};
    renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
    look.draw(renderer, bounds, palette, icons, QuickLook::Clock::now());
    renderer.end_frame();
    CHECK(look.usage().texture_bytes == 0);
    CHECK(look.usage().pixel_bytes == 0);

    {
        const std::scoped_lock lock{gate_mutex};
        release_sharp = true;
    }
    gate_cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    for (int frame = 0; frame < 3; ++frame) {
        renderer.begin_frame(width, height, 1.0F, {0.0F, 0.0F, 0.0F, 1.0F});
        look.draw(renderer, bounds, palette, icons, QuickLook::Clock::now());
        renderer.end_frame();
        CHECK(look.usage().texture_bytes == 0);
        CHECK(look.usage().pixel_bytes == 0);
    }
    CHECK(thumb_calls.load() == 1);
    CHECK(other_type.load() == 0);
    CHECK(sharp_calls.load() == 1);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: sharp image texture skips mipmaps while thumbnails keep them") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 480;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    const fs::path photo = work / "photo.png";
    fs::copy_file(kData / "blocks.png", photo);

    // Gate the sharp Quick Look load so the Quick Look thumbnail stage uploads first. Declared
    // before WorkerPool so synchronization primitives and LoaderGuard outlive worker threads.
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release_sharp = false;

    struct GateGuard {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release;

        GateGuard(std::mutex& m, std::condition_variable& c, bool& r)
            : mutex{m}, cv{c}, release{r} {}

        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
        GateGuard(GateGuard&&) = delete;
        GateGuard& operator=(GateGuard&&) = delete;

        ~GateGuard() {
            {
                const std::scoped_lock lock{mutex};
                release = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        if (req.max_width > 256) {
            std::unique_lock lock{gate_mutex};
            gate_cv.wait_for(lock, 5s, [&] { return release_sharp; });
        }
        return nordend::formats::image::load(req);
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();

    // Grid thumbnails keep mipmaps (GL_LINEAR_MIPMAP_LINEAR and 4/3 byte accounting).
    int thumb_arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&] { ++thumb_arrived; }};
    REQUIRE(thumbnails.get(photo, 1, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&] { return thumb_arrived == 1; }));
    const nordend::ui::Texture* const thumb =
        thumbnails.get(photo, 1, nordend::thumbs::Size::normal);
    REQUIRE(thumb != nullptr);
    CHECK(thumb->has_mipmaps());
    const std::size_t thumb_base = std::size_t{thumb->width()} * thumb->height() * 4;
    CHECK(thumb->bytes() == thumb_base + (thumb_base / 3));
    GLint min_filter = 0;
    glBindTexture(GL_TEXTURE_2D, thumb->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    CHECK(min_filter == GL_LINEAR_MIPMAP_LINEAR);
    thumbnails.end_frame();

    const GateGuard release_on_exit{gate_mutex, gate_cv, release_sharp};

    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {},
                    cache};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return !folder.entries().empty() &&
               folder.mime_of(folder.entries()[0]) != nordend::fs::kUnknownMime &&
               !browser.loading();
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    nordend::ui::KeyEvent key;
    key.keysym = XKB_KEY_Down;
    browser.key(key, Browser::Clock::now());
    key.keysym = XKB_KEY_space;
    browser.key(key, Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return browser.quick_look().usage().pixel_bytes > 0; }));

    const auto draw_browser = [&] {
        renderer.begin_frame(width, height, 1.0F, nordend::ui::Color::rgb(0x000000));
        browser.draw(renderer, {0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height)},
                     nordend::theme::Palette{}, icons, Browser::Clock::now());
        renderer.end_frame();
    };

    // Quick Look's thumbnail stage keeps mipmaps (GL_LINEAR_MIPMAP_LINEAR and 4/3 bytes).
    draw_browser();
    const nordend::ui::Texture* const ql_thumb = browser.quick_look().thumbnail_texture();
    REQUIRE(ql_thumb != nullptr);
    CHECK(browser.quick_look().image_texture() == nullptr);
    CHECK(ql_thumb->has_mipmaps());
    const std::size_t ql_thumb_base = std::size_t{ql_thumb->width()} * ql_thumb->height() * 4;
    CHECK(ql_thumb->bytes() == ql_thumb_base + (ql_thumb_base / 3));
    CHECK(browser.quick_look().usage().texture_bytes == ql_thumb_base + (ql_thumb_base / 3));
    min_filter = 0;
    glBindTexture(GL_TEXTURE_2D, ql_thumb->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    CHECK(min_filter == GL_LINEAR_MIPMAP_LINEAR);

    // Quick Look's sharp image skips mipmaps (GL_LINEAR and exact base byte accounting).
    {
        const std::scoped_lock lock{gate_mutex};
        release_sharp = true;
    }
    gate_cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));

    draw_browser();
    const nordend::ui::Texture* const sharp = browser.quick_look().image_texture();
    REQUIRE(sharp != nullptr);
    CHECK(browser.quick_look().thumbnail_texture() == nullptr);
    CHECK_FALSE(sharp->has_mipmaps());
    const std::size_t sharp_base = std::size_t{sharp->width()} * sharp->height() * 4;
    CHECK(sharp->bytes() == sharp_base);
    CHECK(browser.quick_look().usage().texture_bytes == sharp_base);
    min_filter = 0;
    glBindTexture(GL_TEXTURE_2D, sharp->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    CHECK(min_filter == GL_LINEAR);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: needs_downscale_reload checks 0.5x physical scale on both axes") {
    using nordend::ui::Rect;
    // 1:1 and exactly 0.5x stay as-is; strictly below 0.5x on either axis triggers reload.
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 1000, 800}, 1000, 800, 1.0F));
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 500, 400}, 1000, 800, 1.0F));
    CHECK(QuickLook::needs_downscale_reload({0, 0, 499, 400}, 1000, 800, 1.0F));
    CHECK(QuickLook::needs_downscale_reload({0, 0, 500, 399}, 1000, 800, 1.0F));

    // Wide and tall images trigger when constrained on either axis.
    CHECK(QuickLook::needs_downscale_reload({0, 0, 999, 900}, 2000, 500, 1.0F));
    CHECK(QuickLook::needs_downscale_reload({0, 0, 900, 999}, 500, 2000, 1.0F));

    // HiDPI scale is accounted for in physical pixels.
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 800, 600}, 2000, 1000, 1.5F));
    CHECK(QuickLook::needs_downscale_reload({0, 0, 600, 600}, 2000, 1000, 1.5F));

    // Small images (drawn 1:1) and empty inputs never trigger.
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 800, 600}, 100, 100, 1.0F));
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 0, 600}, 1000, 1000, 1.0F));
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 800, 600}, 0, 1000, 1.0F));
    CHECK_FALSE(QuickLook::needs_downscale_reload({0, 0, 800, 600}, 1000, 1000, 0.0F));
}

TEST_CASE("quick look: shrinking below 0.5x reloads current sharp image after debounce") {
    constexpr std::int32_t large_w = 1000;
    constexpr std::int32_t large_h = 700;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(large_w, large_h);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    fs::copy_file(kData / "blocks.png", work / "a.png");
    fs::copy_file(kData / "blocks.png", work / "b.png");

    // Synchronization primitives and LoaderGuard outlive WorkerPool.
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool gate_second_a = true;
    bool release_second_a = false;
    std::atomic<int> a_loads{0};
    std::atomic<int> b_loads{0};

    struct GateGuard {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release;

        GateGuard(std::mutex& m, std::condition_variable& c, bool& r)
            : mutex{m}, cv{c}, release{r} {}

        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
        GateGuard(GateGuard&&) = delete;
        GateGuard& operator=(GateGuard&&) = delete;

        ~GateGuard() {
            {
                const std::scoped_lock lock{mutex};
                release = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        const bool is_thumb = req.max_width == 256 && req.max_height == 256;
        const std::string name = req.path.filename().string();
        if (!is_thumb) {
            if (name == "a.png") {
                const int call = ++a_loads;
                if (call == 2) {
                    std::unique_lock lock{gate_mutex};
                    if (gate_second_a) {
                        gate_cv.wait_for(lock, 5s, [&] { return release_second_a; });
                    }
                }
            } else if (name == "b.png") {
                ++b_loads;
            }
        }
        // Synthesize a 1200x800 source scaled to fit max_width x max_height.
        constexpr float src_w = 1200.0F;
        constexpr float src_h = 800.0F;
        const float fit = std::min({static_cast<float>(req.max_width) / src_w,
                                    static_cast<float>(req.max_height) / src_h, 1.0F});
        const auto w = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_w * fit)));
        const auto h = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_h * fit)));
        nordend::picture::Loaded loaded;
        loaded.image.width = w;
        loaded.image.height = h;
        loaded.image.rgba.assign(std::size_t{w} * h * 4, 200);
        loaded.full_width = 1200;
        loaded.full_height = 800;
        return loaded;
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    const GateGuard release_on_exit{gate_mutex, gate_cv, release_second_a};

    const auto run_for = [&](std::chrono::milliseconds time) {
        const auto stop = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
        loop.run();
        loop.remove(stop);
    };

    auto folder = std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, work, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, cache, [] {}};

    const QuickLook::Clock::time_point t0 = QuickLook::Clock::now();
    QuickLook::Clock::time_point fake_now = t0;
    look.set_resize_debounce(15ms);
    look.set_resize_clock([&] { return fake_now; });

    const auto draw_at = [&](std::int32_t w, std::int32_t h) {
        renderer.begin_frame(w, h, 1.0F, nordend::ui::Color::rgb(0x000000));
        look.draw(renderer, {0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)},
                  nordend::theme::Palette{}, icons, fake_now);
        renderer.end_frame();
    };

    // Establish initial 1000x700 preview target, then open on a.png.
    folder->set_cursor(0);
    look.open(folder, fake_now);
    REQUIRE(run_until(loop, [&] { return !look.loading() && b_loads.load() == 1; }));
    draw_at(large_w, large_h);

    const nordend::ui::Texture* const old_tex = look.image_texture();
    REQUIRE(old_tex != nullptr);
    const std::uint64_t old_serial = old_tex->serial();
    CHECK(a_loads.load() == 1);
    CHECK(b_loads.load() == 1);
    CHECK_FALSE(look.resize_pending());
    CHECK_FALSE(old_tex->has_mipmaps());

    // A modest shrink (>= 0.5x scale) does not schedule a reload.
    draw_at(760, 560);
    CHECK_FALSE(look.resize_pending());
    CHECK(a_loads.load() == 1);

    // A burst of shrink frames below 0.5x coalesces into one debounced reload.
    draw_at(460, 340);
    CHECK(look.resize_pending());
    fake_now += 5ms;
    draw_at(400, 300);
    fake_now += 5ms;
    draw_at(360, 260);
    CHECK(look.resize_pending());
    CHECK(a_loads.load() == 1);
    CHECK(look.image_texture() == old_tex);
    CHECK(look.thumbnail_texture() == nullptr);

    // Before debounce elapses on the injected clock, the reload must not start.
    fake_now += 5ms;
    run_for(30ms);
    CHECK(look.resize_pending());
    CHECK(a_loads.load() == 1);

    // Once quiet for debounce, only the current slot (a.png) reloads; neighbour b.png stays
    // untouched.
    fake_now += 20ms;
    REQUIRE(run_until(loop, [&] { return a_loads.load() == 2; }));
    CHECK_FALSE(look.resize_pending());
    CHECK(b_loads.load() == 1);
    CHECK(look.loading());

    // While the replacement is in flight, the old sharp texture stays on screen (no thumbnail
    // flash).
    draw_at(360, 260);
    CHECK(look.image_texture() == old_tex);
    CHECK(look.thumbnail_texture() == nullptr);

    // Release the replacement and verify the swap to the smaller non-mipmapped texture.
    {
        const std::scoped_lock lock{gate_mutex};
        release_second_a = true;
    }
    gate_cv.notify_all();
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_at(360, 260);

    const nordend::ui::Texture* const new_tex = look.image_texture();
    REQUIRE(new_tex != nullptr);
    CHECK(new_tex->serial() != old_serial);
    CHECK(new_tex->width() <= 296);
    CHECK(new_tex->height() <= 152);
    CHECK_FALSE(new_tex->has_mipmaps());
    CHECK(look.thumbnail_texture() == nullptr);
    CHECK_FALSE(look.resize_pending());
    GLint min_filter = 0;
    glBindTexture(GL_TEXTURE_2D, new_tex->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    CHECK(min_filter == GL_LINEAR);

    // Repeated draws at the same small size must not loop reloads.
    for (int i = 0; i < 3; ++i) {
        draw_at(360, 260);
    }
    fake_now += 40ms;
    run_for(30ms);
    CHECK(a_loads.load() == 2);
    CHECK_FALSE(look.resize_pending());

    // Growing the window back up does not reload.
    draw_at(large_w, large_h);
    fake_now += 40ms;
    run_for(30ms);
    CHECK(a_loads.load() == 2);
    CHECK_FALSE(look.resize_pending());

    // Switching slots before the resize timer fires cancels it without reloading b.png.
    folder->set_cursor(1);
    look.follow(folder, fake_now);
    draw_at(360, 260);
    CHECK(look.resize_pending());
    folder->set_cursor(0);
    look.follow(folder, fake_now);
    CHECK_FALSE(look.resize_pending());
    fake_now += 40ms;
    run_for(30ms);
    CHECK(b_loads.load() == 1);

    // Closing Quick Look before the resize timer fires also cancels it without reloading b.png.
    folder->set_cursor(1);
    look.follow(folder, fake_now);
    draw_at(360, 260);
    CHECK(look.resize_pending());
    look.close();
    CHECK_FALSE(look.resize_pending());
    fake_now += 40ms;
    run_for(30ms);
    CHECK(b_loads.load() == 1);

    // GPU reset while a resize timer is pending cancels the timer and recovers cleanly.
    {
        const std::scoped_lock lock{gate_mutex};
        gate_second_a = false;
    }
    folder->set_cursor(0);
    look.open(folder, fake_now);
    draw_at(large_w, large_h);
    // Reset to large first, then open at large so a.png loads large, then shrink to arm timer.
    look.close();
    look.open(folder, fake_now);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_at(large_w, large_h);
    REQUIRE(look.image_texture() != nullptr);
    draw_at(360, 260);
    CHECK(look.resize_pending());

    renderer.abandon_gl();
    REQUIRE(gl->recreate());
    renderer.recreate();
    look.on_context_lost();
    CHECK_FALSE(look.resize_pending());
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_at(360, 260);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(look.image_texture()->width() <= 296);
    CHECK(look.image_texture()->height() <= 152);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: growing back cancels in-flight shrink reload and drops late smaller image") {
    constexpr std::int32_t large_w = 1000;
    constexpr std::int32_t large_h = 700;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(large_w, large_h);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    fs::copy_file(kData / "blocks.png", work / "a.png");

    // Synchronization primitives and LoaderGuard outlive WorkerPool.
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release_second = false;
    std::atomic<int> loads{0};

    struct GateGuard {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& release;

        GateGuard(std::mutex& m, std::condition_variable& c, bool& r)
            : mutex{m}, cv{c}, release{r} {}

        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
        GateGuard(GateGuard&&) = delete;
        GateGuard& operator=(GateGuard&&) = delete;

        ~GateGuard() {
            {
                const std::scoped_lock lock{mutex};
                release = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        const int call = ++loads;
        if (call == 2) {
            std::unique_lock lock{gate_mutex};
            gate_cv.wait_for(lock, 5s, [&] { return release_second; });
        }
        constexpr float src_w = 1200.0F;
        constexpr float src_h = 800.0F;
        const float fit = std::min({static_cast<float>(req.max_width) / src_w,
                                    static_cast<float>(req.max_height) / src_h, 1.0F});
        const auto w = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_w * fit)));
        const auto h = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_h * fit)));
        nordend::picture::Loaded loaded;
        loaded.image.width = w;
        loaded.image.height = h;
        loaded.image.rgba.assign(std::size_t{w} * h * 4, 200);
        loaded.full_width = 1200;
        loaded.full_height = 800;
        return loaded;
    });

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    const GateGuard release_on_exit{gate_mutex, gate_cv, release_second};

    const auto run_for = [&](std::chrono::milliseconds time) {
        const auto stop = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
        loop.run();
        loop.remove(stop);
    };

    auto folder = std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, work, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, nullptr, [] {}};

    QuickLook::Clock::time_point fake_now = QuickLook::Clock::now();
    look.set_resize_debounce(15ms);
    look.set_resize_clock([&] { return fake_now; });

    const auto draw_at = [&](std::int32_t w, std::int32_t h) {
        renderer.begin_frame(w, h, 1.0F, nordend::ui::Color::rgb(0x000000));
        look.draw(renderer, {0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)},
                  nordend::theme::Palette{}, icons, fake_now);
        renderer.end_frame();
    };

    folder->set_cursor(0);
    look.open(folder, fake_now);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_at(large_w, large_h);

    const nordend::ui::Texture* const large_tex = look.image_texture();
    REQUIRE(large_tex != nullptr);
    const std::uint64_t large_serial = large_tex->serial();
    const std::uint32_t large_tex_w = large_tex->width();
    const std::uint32_t large_tex_h = large_tex->height();
    CHECK(loads.load() == 1);

    // Case 1: window grows back while the shrink reload is still in flight on a worker.
    draw_at(360, 260);
    CHECK(look.resize_pending());
    fake_now += 20ms;
    REQUIRE(run_until(loop, [&] { return loads.load() == 2; }));
    CHECK(look.loading());

    // Growing back cancels the in-flight reload and preserves the large sharp texture.
    draw_at(large_w, large_h);
    CHECK_FALSE(look.loading());
    CHECK_FALSE(look.resize_pending());
    {
        const std::scoped_lock lock{gate_mutex};
        release_second = true;
    }
    gate_cv.notify_all();
    run_for(30ms);
    draw_at(large_w, large_h);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(look.image_texture()->serial() == large_serial);
    CHECK(look.image_texture()->width() == large_tex_w);
    CHECK(look.image_texture()->height() == large_tex_h);
    CHECK(look.usage().pixel_bytes == 0);

    // Case 2: shrink reload finishes and delivers its smaller pixels, then the window grows back
    // before the next draw — draw_image() drops the smaller pixels without replacing the texture.
    draw_at(360, 260);
    CHECK(look.resize_pending());
    fake_now += 20ms;
    REQUIRE(run_until(loop, [&] { return loads.load() == 3 && !look.loading(); }));
    CHECK(look.usage().pixel_bytes > 0);

    draw_at(large_w, large_h);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(look.image_texture()->serial() == large_serial);
    CHECK(look.image_texture()->width() == large_tex_w);
    CHECK(look.image_texture()->height() == large_tex_h);
    CHECK(look.usage().pixel_bytes == 0);

    // Requested bounds were restored to the preserved texture, so shrinking again arms reload.
    draw_at(360, 260);
    CHECK(look.resize_pending());
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: file commands act only on the shown entry, and do nothing when it drifted") {
    nordend::test::TempDir trash_dir;
    Fixture f;
    f.browser.set_home_trash(trash_dir.path);
    REQUIRE(f.settle());

    auto& look = f.browser.quick_look();
    auto& folder = f.browser.columns().column(0).folder();
    const auto has_entry = [&folder](std::string_view name) {
        return std::ranges::any_of(folder.entries(),
                                   [name](const auto& entry) { return entry.name == name; });
    };

    // Select a.png, b.jpg and notes.txt; cursor lands on notes.txt.
    f.press(XKB_KEY_Down);                   // sub
    f.press(XKB_KEY_Down);                   // a.png
    f.press(XKB_KEY_Down, {.shift = true});  // a.png, b.jpg
    f.press(XKB_KEY_Down, {.shift = true});  // a.png, b.jpg, notes.txt
    REQUIRE(folder.selected_count() == 3);

    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "notes.txt");

    // Ctrl+X cuts only the shown file.
    f.press(XKB_KEY_x, {.ctrl = true});
    CHECK(f.browser.cut_marks().names == std::unordered_set<std::string>{"notes.txt"});

    // F2 edits only the shown file, not the multi-selection underneath.
    f.press(XKB_KEY_F2);
    REQUIRE(f.browser.name_editor().active());
    CHECK(f.browser.name_editor().field().text() == "notes.txt");
    f.press(XKB_KEY_Escape);
    REQUIRE_FALSE(f.browser.name_editor().active());

    // Shift+Delete asks only about the shown file.
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "notes.txt");
    f.press(XKB_KEY_Delete, {.shift = true});
    REQUIRE(f.browser.confirm_dialog().is_open());
    CHECK(f.browser.confirm_dialog().title() == "Delete “notes.txt” permanently?");
    f.press(XKB_KEY_Escape);
    REQUIRE_FALSE(f.browser.confirm_dialog().is_open());

    // Context menu and command palette also act only on the shown file.
    f.press(XKB_KEY_Menu);
    REQUIRE(f.browser.context_menu().is_open());
    const auto menu_erase =
        std::ranges::find(f.browser.context_menu().items(), "erase", &nordend::views::MenuItem::id);
    REQUIRE(menu_erase != f.browser.context_menu().items().end());
    const auto erase_action = menu_erase->action;
    f.press(XKB_KEY_Escape);
    REQUIRE_FALSE(f.browser.context_menu().is_open());
    erase_action();
    REQUIRE(f.browser.confirm_dialog().is_open());
    CHECK(f.browser.confirm_dialog().title() == "Delete “notes.txt” permanently?");
    f.press(XKB_KEY_Escape);
    REQUIRE_FALSE(f.browser.confirm_dialog().is_open());

    const auto palette_open = f.browser.palette_items();
    const auto has_palette = [](const std::vector<nordend::views::PaletteItem>& items,
                                std::string_view id) {
        return std::ranges::any_of(items, [id](const auto& item) { return item.id == id; });
    };
    CHECK(has_palette(palette_open, "command:open"));
    CHECK(has_palette(palette_open, "command:trash"));
    CHECK(has_palette(palette_open, "command:rename"));

    // Delete trashes only the shown file, leaving the rest of the selection intact.
    f.press(XKB_KEY_Delete);
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
    CHECK_FALSE(fs::exists(f.dir.path / "notes.txt"));
    CHECK(fs::exists(f.dir.path / "a.png"));
    CHECK(fs::exists(f.dir.path / "b.jpg"));
    f.press(XKB_KEY_Escape);  // close Quick Look
    REQUIRE(run_until(f.loop, [&] { return !has_entry("notes.txt"); }));
    CHECK(folder.entries().size() == 3);

    // Cursor outside the selection (a.png selected, cursor on b.jpg): Delete trashes b.jpg, not
    // a.png.
    folder.select_name("a.png");
    f.press(XKB_KEY_Down, {.ctrl = true});
    REQUIRE(folder.cursor_entry() != nullptr);
    REQUIRE(folder.cursor_entry()->name == "b.jpg");
    REQUIRE(folder.selected_names() == std::vector<std::string>{"a.png"});

    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "b.jpg");
    f.press(XKB_KEY_Delete);
    REQUIRE(run_until(f.loop, [&f] { return f.browser.transfers_pending() == 0; }));
    CHECK_FALSE(fs::exists(f.dir.path / "b.jpg"));
    CHECK(fs::exists(f.dir.path / "a.png"));
    f.press(XKB_KEY_Escape);
    REQUIRE(run_until(f.loop, [&] { return !has_entry("b.jpg"); }));
    CHECK(folder.entries().size() == 2);

    // Shown file renamed behind Quick Look's back before follow(): Delete, Cut, Rename and Menu do
    // nothing.
    folder.select_name("a.png");
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "a.png");
    fs::rename(f.dir.path / "a.png", f.dir.path / "moved.png");
    REQUIRE(run_until(f.loop, [&] {
        return folder.cursor_entry() != nullptr && folder.cursor_entry()->name == "moved.png";
    }));
    REQUIRE(look.shown() == "a.png");

    f.press(XKB_KEY_x, {.ctrl = true});
    CHECK_FALSE(f.browser.cut_marks().names.contains("moved.png"));
    f.press(XKB_KEY_Delete);
    CHECK(f.browser.transfers_pending() == 0);
    CHECK(fs::exists(f.dir.path / "moved.png"));
    f.press(XKB_KEY_F2);
    CHECK_FALSE(f.browser.name_editor().active());
    f.press(XKB_KEY_Menu);
    CHECK_FALSE(f.browser.context_menu().is_open());

    const auto palette_drifted = f.browser.palette_items();
    CHECK_FALSE(has_palette(palette_drifted, "command:open"));
    CHECK_FALSE(has_palette(palette_drifted, "command:trash"));
    CHECK_FALSE(has_palette(palette_drifted, "command:erase"));
    CHECK_FALSE(has_palette(palette_drifted, "command:rename"));
    CHECK_FALSE(has_palette(palette_drifted, "command:cut"));

    // Split view: switching panes closes Quick Look, so the other pane acts on its own selection.
    f.press(XKB_KEY_Escape);
    f.browser.toggle_split();
    REQUIRE(f.browser.is_split());
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.loading(); }));
    f.press(XKB_KEY_Down);  // sub
    f.press(XKB_KEY_Down);  // moved.png
    f.press(XKB_KEY_space);
    REQUIRE(look.is_open());
    REQUIRE(look.shown() == "moved.png");
    f.browser.switch_pane();
    CHECK_FALSE(look.is_open());
    f.press(XKB_KEY_x, {.ctrl = true});
    CHECK(f.browser.cut_marks().names == std::unordered_set<std::string>{"moved.png"});
}

namespace {

std::shared_ptr<nordend::views::Folder> open_sniffed_folder(
    EventLoop& loop, WorkerPool& pool, nordend::fs::DirectoryWatcher& watcher,
    const std::shared_ptr<const nordend::fs::MimeDatabase>& mime, const fs::path& dir) {
    auto folder = std::make_shared<nordend::views::Folder>(loop, pool, watcher, mime, dir, [] {});
    REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    folder->sniff(0, folder->entries().size());
    REQUIRE(run_until(loop, [&] {
        return std::ranges::all_of(folder->entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder->mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));
    return folder;
}

nordend::picture::Loaded synthetic_loaded(const nordend::picture::LoadRequest& req, float src_w,
                                          float src_h) {
    const float fit = std::min({static_cast<float>(req.max_width) / src_w,
                                static_cast<float>(req.max_height) / src_h, 1.0F});
    const auto w = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_w * fit)));
    const auto h = static_cast<std::uint32_t>(std::max(1.0F, std::round(src_h * fit)));
    nordend::picture::Loaded loaded;
    loaded.image.width = w;
    loaded.image.height = h;
    loaded.image.rgba.assign(std::size_t{w} * h * 4, 180);
    loaded.full_width = static_cast<std::uint32_t>(src_w);
    loaded.full_height = static_cast<std::uint32_t>(src_h);
    return loaded;
}

}  // namespace

TEST_CASE("quick look: retains recently shown sharp photos within count and byte budgets") {
    const nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    for (int i = 0; i < 12; ++i) {
        fs::copy_file(kData / "blocks.png", work / std::format("{:02d}.png", i));
    }

    std::mutex mutex;
    std::unordered_map<std::string, int> loads;
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        {
            const std::scoped_lock lock{mutex};
            ++loads[req.path.filename().string()];
        }
        return synthetic_loaded(req, 48.0F, 32.0F);
    });
    const auto count = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return loads[name];
    };

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    auto folder = open_sniffed_folder(loop, pool, watcher, mime, work);

    constexpr std::size_t kOnePhotoBytes = std::size_t{48} * 32 * 4;
    QuickLook look{loop, pool, mime, nullptr, [] {}};
    const auto visit = [&](std::size_t index) {
        folder->set_cursor(index);
        if (look.is_open()) {
            look.follow(folder);
        } else {
            look.open(folder, QuickLook::Clock::now());
        }
        REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    };

    // Returning two or more photos back reuses the retained slot without decoding again.
    for (std::size_t i = 0; i <= 3; ++i) {
        visit(i);
    }
    CHECK(count("00.png") == 1);
    CHECK(look.usage().slots >= 4);
    folder->set_cursor(0);
    look.follow(folder);
    CHECK_FALSE(look.loading());
    CHECK(count("00.png") == 1);

    // Count limit: at most 8 retained photos beyond current (11) and neighbour (10); 00..01 drop.
    look.close();
    {
        const std::scoped_lock lock{mutex};
        loads.clear();
    }
    for (std::size_t i = 0; i <= 11; ++i) {
        visit(i);
    }
    CHECK(look.usage().slots == 10);
    CHECK(look.usage().pixel_bytes == 10 * kOnePhotoBytes);
    folder->set_cursor(2);
    look.follow(folder);
    CHECK_FALSE(look.loading());
    CHECK(count("02.png") == 1);
    visit(0);
    CHECK(count("00.png") == 2);

    // Byte budget evicts least recently shown retained photos but never current or neighbours.
    look.close();
    look.set_retained_budget(4 * kOnePhotoBytes);
    {
        const std::scoped_lock lock{mutex};
        loads.clear();
    }
    for (std::size_t i = 0; i <= 4; ++i) {
        visit(i);
    }
    REQUIRE(run_until(loop, [&] {
        return look.usage().slots == 4 && look.usage().pixel_bytes == 4 * kOnePhotoBytes;
    }));
    folder->set_cursor(2);
    look.follow(folder);
    CHECK_FALSE(look.loading());
    visit(0);
    CHECK(count("00.png") == 2);

    look.set_retained_budget(1);
    visit(3);
    CHECK(look.usage().slots >= 1);
    look.close();
    CHECK(look.usage().slots == 0);
}

TEST_CASE("quick look: retained photo reloads on disk change, larger window and context loss") {
    constexpr std::int32_t large_w = 1000;
    constexpr std::int32_t large_h = 700;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(large_w, large_h);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    const nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    for (int i = 0; i < 4; ++i) {
        fs::copy_file(kData / "blocks.png", work / std::format("{:02d}.png", i));
    }

    std::mutex mutex;
    std::unordered_map<std::string, int> loads;
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        {
            const std::scoped_lock lock{mutex};
            ++loads[req.path.filename().string()];
        }
        return synthetic_loaded(req, 1200.0F, 800.0F);
    });
    const auto count = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return loads[name];
    };

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    auto folder = open_sniffed_folder(loop, pool, watcher, mime, work);

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    QuickLook look{loop, pool, mime, nullptr, [] {}};
    const auto now = QuickLook::Clock::now();
    const auto draw_at = [&](std::int32_t w, std::int32_t h) {
        renderer.begin_frame(w, h, 1.0F, nordend::ui::Color::rgb(0x000000));
        look.draw(renderer, {0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)},
                  nordend::theme::Palette{}, icons, now);
        renderer.end_frame();
    };
    const auto show = [&](std::size_t index, std::int32_t w, std::int32_t h) {
        folder->set_cursor(index);
        if (look.is_open()) {
            look.follow(folder, now);
        } else {
            look.open(folder, now);
        }
        REQUIRE(run_until(loop, [&] { return !look.loading(); }));
        draw_at(w, h);
    };

    // Larger window discards a retained photo decoded for a smaller target and loads it fresh.
    show(3, 360, 260);
    look.close();
    show(0, 360, 260);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(look.image_texture()->width() <= 296);

    show(3, large_w, large_h);
    const int loads_00 = count("00.png");
    show(0, large_w, large_h);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(count("00.png") == loads_00 + 1);
    CHECK(look.image_texture()->width() > 600);

    // Modifying a retained photo on disk changes its key so revisiting reloads it.
    show(3, large_w, large_h);
    const int loads_00_mod = count("00.png");
    const std::uint64_t size_before = folder->entries()[0].size;
    std::ofstream{work / "00.png", std::ios::binary | std::ios::app} << "more";
    folder->reload();
    REQUIRE(run_until(loop, [&] {
        return !folder->model().loading() && !folder->entries().empty() &&
               folder->entries()[0].size != size_before;
    }));
    folder->sniff(0, folder->entries().size());
    REQUIRE(run_until(
        loop, [&] { return folder->mime_of(folder->entries()[0]) != nordend::fs::kUnknownMime; }));
    show(0, large_w, large_h);
    CHECK(count("00.png") == loads_00_mod + 1);

    // Context loss drops all retained textures and reloads only the active view.
    renderer.abandon_gl();
    REQUIRE(gl->recreate());
    renderer.recreate();
    look.on_context_lost();
    CHECK(look.usage().texture_bytes == 0);
    CHECK(look.usage().slots <= 2);
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));
    draw_at(large_w, large_h);
    REQUIRE(look.image_texture() != nullptr);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("quick look: neighbours start only after the current photo finishes or fails") {
    const nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    for (const char* name :
         {"00_first.png", "01_second.png", "02_third.png", "03_bad.png", "04_after_bad.png"}) {
        fs::copy_file(kData / "blocks.png", work / name);
    }

    // Synchronization primitives and LoaderGuard outlive WorkerPool.
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_set<std::string> blocked{"00_first.png", "03_bad.png"};
    std::unordered_set<std::string> entered;
    std::unordered_set<std::string> cancelled;
    std::unordered_map<std::string, int> loads;
    bool shutdown = false;

    struct ReleaseAll {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& shutdown;

        ~ReleaseAll() {
            {
                const std::scoped_lock lock{mutex};
                shutdown = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        const std::string name = req.path.filename().string();
        {
            std::unique_lock lock{mutex};
            ++loads[name];
            entered.insert(name);
            cv.notify_all();
            while (!shutdown && blocked.contains(name) && !(req.stopped && req.stopped())) {
                cv.wait_for(lock, 2ms);
            }
            if (req.stopped && req.stopped()) {
                cancelled.insert(name);
            }
        }
        if (name == "03_bad.png") {
            nordend::picture::Loaded failed;
            failed.failure = nordend::picture::Failure::damaged;
            return failed;
        }
        return synthetic_loaded(req, 48.0F, 32.0F);
    });
    const auto count = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return loads[name];
    };
    const auto has_entered = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return entered.contains(name);
    };
    const auto unblock = [&](const std::string& name) {
        {
            const std::scoped_lock lock{mutex};
            blocked.erase(name);
        }
        cv.notify_all();
    };

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    const ReleaseAll release_guard{mutex, cv, shutdown};
    const auto run_for = [&](std::chrono::milliseconds time) {
        const auto stop = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
        loop.run();
        loop.remove(stop);
    };
    auto folder = open_sniffed_folder(loop, pool, watcher, mime, work);
    QuickLook look{loop, pool, mime, nullptr, [] {}};

    // Neighbour waits until current finishes, then starts automatically and stays intact on step.
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return has_entered("00_first.png"); }));
    run_for(30ms);
    CHECK(count("01_second.png") == 0);
    unblock("00_first.png");
    REQUIRE(run_until(loop, [&] { return !look.loading() && count("01_second.png") == 1; }));
    REQUIRE(
        run_until(loop, [&] { return look.usage().pixel_bytes == std::size_t{48} * 32 * 4 * 2; }));
    folder->set_cursor(1);
    look.follow(folder);
    CHECK_FALSE(look.loading());
    CHECK(count("00_first.png") == 1);
    REQUIRE(run_until(loop, [&] { return count("02_third.png") == 1; }));

    // Neighbour also starts after a failing current photo.
    folder->set_cursor(3);
    look.follow(folder);
    REQUIRE(run_until(loop, [&] { return has_entered("03_bad.png"); }));
    run_for(30ms);
    CHECK(count("04_after_bad.png") == 0);
    unblock("03_bad.png");
    REQUIRE(run_until(loop, [&] { return !look.loading() && count("04_after_bad.png") == 1; }));

    // Fast step cancels the unfinished previous photo and does not start the next neighbour.
    look.close();
    {
        const std::scoped_lock lock{mutex};
        blocked = {"00_first.png", "01_second.png"};
        entered.clear();
        cancelled.clear();
        loads.clear();
    }
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return has_entered("00_first.png"); }));
    folder->set_cursor(1);
    look.follow(folder);
    REQUIRE(run_until(loop, [&] { return has_entered("01_second.png"); }));
    REQUIRE(run_until(loop, [&] {
        const std::scoped_lock lock{mutex};
        return cancelled.contains("00_first.png");
    }));
    run_for(30ms);
    CHECK(count("02_third.png") == 0);
    unblock("00_first.png");
    unblock("01_second.png");
    REQUIRE(run_until(loop, [&] { return !look.loading() && count("02_third.png") == 1; }));
}

TEST_CASE("quick look: info pane requests no thumbnails while Quick Look is open") {
    constexpr std::int32_t width = 1000;
    constexpr std::int32_t height = 700;
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    const nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    fs::copy_file(kData / "blocks.png", work / "a.png");
    fs::copy_file(kData / "blocks.png", work / "b.png");

    // InfoPane asks Thumbnails for x_large (512) or xx_large (1024), whereas Quick Look asks for
    // 256x256 thumbnails and window-sized (non-square) sharp images.
    std::atomic<int> info_thumb_loads{0};
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        if (!req.font && req.max_width == req.max_height && req.max_width >= 512) {
            ++info_thumb_loads;
        }
        return nordend::formats::image::load(req);
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {},
                    cache};
    browser.open(work);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        return folder.entries().size() == 2 &&
               std::ranges::all_of(folder.entries(),
                                   [&folder](const nordend::fs::Entry& entry) {
                                       return folder.mime_of(entry) != nordend::fs::kUnknownMime;
                                   }) &&
               !browser.loading();
    }));

    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto draw = [&](Browser::Clock::time_point now) {
        renderer.begin_frame(width, height, 1.0F, nordend::ui::Color::rgb(0x000000));
        browser.draw(renderer, {0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height)},
                     nordend::theme::Palette{}, icons, now);
        renderer.end_frame();
    };
    const auto press = [&](xkb_keysym_t keysym, Browser::Clock::time_point now) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        browser.key(event, now);
    };

    const auto t0 = Browser::Clock::now();
    press(XKB_KEY_Down, t0);
    press(XKB_KEY_space, t0);
    draw(t0);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    press(XKB_KEY_Down, t0 + 10ms);
    draw(t0 + 10ms);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(browser.info_pane().thumbnails_paused());
    CHECK(info_thumb_loads.load() == 0);

    // Closing Quick Look resumes normal InfoPane thumbnail loading.
    press(XKB_KEY_Escape, t0 + 20ms);
    draw(t0 + 20ms);
    CHECK_FALSE(browser.info_pane().thumbnails_paused());
    REQUIRE(run_until(loop, [&] { return info_thumb_loads.load() == 1 && !browser.loading(); }));
}

TEST_CASE("quick look: waits for a pause when stepping past slow photos") {
    const nordend::test::TempDir dir;
    const fs::path work = dir.path / "work";
    fs::create_directory(work);
    for (int i = 0; i < 6; ++i) {
        fs::copy_file(kData / "blocks.png", work / std::format("{:02d}.png", i));
    }

    // Synchronization primitives and LoaderGuard outlive WorkerPool.
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_set<std::string> blocked{"00.png", "02.png", "04.png"};
    std::unordered_set<std::string> entered;
    std::unordered_map<std::string, int> loads;
    bool shutdown = false;

    struct ReleaseAll {
        std::mutex& mutex;
        std::condition_variable& cv;
        bool& shutdown;

        ~ReleaseAll() {
            {
                const std::scoped_lock lock{mutex};
                shutdown = true;
            }
            cv.notify_all();
        }
    };

    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&](const nordend::picture::LoadRequest& req) {
        const std::string name = req.path.filename().string();
        {
            std::unique_lock lock{mutex};
            ++loads[name];
            entered.insert(name);
            cv.notify_all();
            while (!shutdown && blocked.contains(name) && !(req.stopped && req.stopped())) {
                cv.wait_for(lock, 2ms);
            }
        }
        return synthetic_loaded(req, 48.0F, 32.0F);
    });
    const auto count = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return loads[name];
    };
    const auto has_entered = [&](const std::string& name) {
        const std::scoped_lock lock{mutex};
        return entered.contains(name);
    };
    const auto unblock = [&](const std::string& name) {
        {
            const std::scoped_lock lock{mutex};
            blocked.erase(name);
        }
        cv.notify_all();
    };

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    const ReleaseAll release_guard{mutex, cv, shutdown};
    const auto run_for = [&](std::chrono::milliseconds time) {
        const auto stop = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
        loop.run();
        loop.remove(stop);
    };
    auto folder = open_sniffed_folder(loop, pool, watcher, mime, work);
    QuickLook look{loop, pool, mime, cache, [] {}};

    // Fast stepping through three slow photos (00 -> 01 -> 02) skips the middle photo completely.
    folder->set_cursor(0);
    look.open(folder, QuickLook::Clock::now());
    REQUIRE(run_until(loop, [&] { return has_entered("00.png"); }));
    folder->set_cursor(1);
    look.follow(folder);
    folder->set_cursor(2);
    look.follow(folder);
    CHECK(look.settle_pending());
    CHECK(look.loading());
    CHECK(count("01.png") == 0);
    CHECK(count("02.png") == 0);

    REQUIRE(run_until(loop, [&] { return has_entered("02.png"); }));
    CHECK_FALSE(look.settle_pending());
    CHECK(count("01.png") == 0);
    CHECK(count("02.png") == 1);
    unblock("00.png");
    unblock("02.png");
    REQUIRE(run_until(loop, [&] { return !look.loading(); }));

    // A single step from a finished photo (02 -> 04) starts immediately without arming the timer.
    folder->set_cursor(4);
    look.follow(folder);
    CHECK_FALSE(look.settle_pending());
    REQUIRE(run_until(loop, [&] { return has_entered("04.png"); }));

    // Closing Quick Look during the settle delay cancels the timer and starts nothing for 05.
    folder->set_cursor(5);
    look.follow(folder);
    CHECK(look.settle_pending());
    CHECK(look.loading());
    look.close();
    CHECK_FALSE(look.settle_pending());
    unblock("04.png");
    run_for(QuickLook::kSettleDelay + 40ms);
    CHECK(count("05.png") == 0);
}
