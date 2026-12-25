#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/archive/archive.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/confirm_dialog.hpp"
#include "nordend/views/title_bar.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::ui::Rect;
using nordend::views::Browser;
using nordend::views::ConfirmDialog;
using nordend::views::TitleBar;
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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

PointerEvent press_left(float x, float y) {
    PointerEvent event;
    event.kind = PointerEvent::Kind::press;
    event.button = PointerButton::left;
    event.click_count = 1;
    event.x = x;
    event.y = y;
    return event;
}

PointerEvent release_left(float x, float y) {
    PointerEvent event;
    event.kind = PointerEvent::Kind::release;
    event.button = PointerButton::left;
    event.x = x;
    event.y = y;
    return event;
}

PointerEvent motion(float x, float y) {
    PointerEvent event;
    event.kind = PointerEvent::Kind::motion;
    event.x = x;
    event.y = y;
    return event;
}

std::unique_ptr<nordend::ui::Offscreen> offscreen(std::int32_t width, std::int32_t height) {
    try {
        return std::make_unique<nordend::ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

void open_folder(EventLoop& loop, Browser& browser, const fs::path& path) {
    browser.open(path);
    REQUIRE(run_until(loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == path &&
               !browser.details().folder()->model().loading();
    }));
}

void copy_file(EventLoop& loop, Browser& browser, const fs::path& from, const std::string& name,
               const fs::path& to) {
    open_folder(loop, browser, from);
    browser.details().folder()->select_name(name);
    browser.take_selection(false);
    open_folder(loop, browser, to);
    browser.paste();
}

bool run_palette_item(Browser& browser, const std::string& id) {
    const std::vector<nordend::views::PaletteItem> items = browser.palette_items();
    const auto it = std::ranges::find(items, id, &nordend::views::PaletteItem::id);
    if (it == items.end() || !it->action) {
        return false;
    }
    it->action();
    return true;
}

}  // namespace

TEST_CASE("confirm dialog: Default::cancel makes Enter cancel and only clicking action confirms") {
    ConfirmDialog dialog{[] {}};
    std::optional<bool> result;

    // Default::action (existing behavior): Enter confirms, Escape cancels.
    dialog.open("Delete?", "1 item", "Delete", [&](bool confirmed) { result = confirmed; });
    CHECK(dialog.key(key(XKB_KEY_Return)));
    CHECK_FALSE(dialog.is_open());
    CHECK(result == std::optional<bool>{true});

    result.reset();
    dialog.open("Delete?", "1 item", "Delete", [&](bool confirmed) { result = confirmed; });
    CHECK(dialog.key(key(XKB_KEY_Escape)));
    CHECK_FALSE(dialog.is_open());
    CHECK(result == std::optional<bool>{false});

    // Default::cancel: Return, KP_Enter and Escape all cancel.
    constexpr std::array<xkb_keysym_t, 3> cancel_keys{
        XKB_KEY_Return,
        XKB_KEY_KP_Enter,
        XKB_KEY_Escape,
    };
    for (const xkb_keysym_t sym : cancel_keys) {
        result.reset();
        dialog.open(
            "Stop the transfer and quit?", "Copying 1 item", "Stop and Quit",
            [&](bool confirmed) { result = confirmed; },
            "Files already done stay where they went; the one in progress is not kept.",
            ConfirmDialog::Default::cancel);
        CHECK(dialog.key(key(sym)));
        CHECK_FALSE(dialog.is_open());
        CHECK(result == std::optional<bool>{false});
    }

    // confirm() confirms directly.
    result.reset();
    dialog.open(
        "Stop the transfer and quit?", "Copying 1 item", "Stop and Quit",
        [&](bool confirmed) { result = confirmed; },
        "Files already done stay where they went; the one in progress is not kept.",
        ConfirmDialog::Default::cancel);
    dialog.confirm();
    CHECK_FALSE(dialog.is_open());
    CHECK(result == std::optional<bool>{true});

    // Pointer clicks on Cancel and Stop and Quit after draw.
    auto gl = offscreen(900, 640);
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    const nordend::theme::Palette palette{};
    const Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};

    result.reset();
    dialog.open(
        "Stop the transfer and quit?", "Copying 1 item", "Stop and Quit",
        [&](bool confirmed) { result = confirmed; },
        "Files already done stay where they went; the one in progress is not kept.",
        ConfirmDialog::Default::cancel);
    renderer.begin_frame(900, 640, 1.0F, {});
    dialog.draw(renderer, bounds, palette);
    renderer.end_frame();
    const Rect cancel_rect = dialog.cancel_button();
    const Rect action_rect = dialog.action_button();
    REQUIRE_FALSE(cancel_rect.empty());
    REQUIRE_FALSE(action_rect.empty());
    CHECK(cancel_rect.right() < action_rect.x);

    dialog.pointer(press_left(cancel_rect.x + (cancel_rect.width / 2.0F), cancel_rect.y + 10.0F));
    CHECK_FALSE(dialog.is_open());
    CHECK(result == std::optional<bool>{false});

    result.reset();
    dialog.open(
        "Stop the transfer and quit?", "Copying 1 item", "Stop and Quit",
        [&](bool confirmed) { result = confirmed; },
        "Files already done stay where they went; the one in progress is not kept.",
        ConfirmDialog::Default::cancel);
    renderer.begin_frame(900, 640, 1.0F, {});
    dialog.draw(renderer, bounds, palette);
    renderer.end_frame();
    dialog.pointer(press_left(action_rect.x + (action_rect.width / 2.0F), action_rect.y + 10.0F));
    CHECK_FALSE(dialog.is_open());
    CHECK(result == std::optional<bool>{true});
    CHECK(dialog.action_button().empty());
    CHECK(dialog.cancel_button().empty());

    // Reopening clears buttons_ so a click before the first draw() does nothing.
    result.reset();
    dialog.open(
        "Stop the transfer and quit?", "Copying 1 item", "Stop and Quit",
        [&](bool confirmed) { result = confirmed; },
        "Files already done stay where they went; the one in progress is not kept.",
        ConfirmDialog::Default::cancel);
    CHECK(dialog.action_button().empty());
    dialog.pointer(press_left(action_rect.x + (action_rect.width / 2.0F), action_rect.y + 10.0F));
    CHECK(dialog.is_open());
    CHECK_FALSE(result.has_value());

    // Narrow window: both buttons fit inside the card padding without overlapping.
    const Rect narrow{0.0F, 0.0F, 220.0F, 400.0F};
    renderer.begin_frame(900, 640, 1.0F, {});
    dialog.draw(renderer, narrow, palette);
    renderer.end_frame();
    const Rect narrow_cancel = dialog.cancel_button();
    const Rect narrow_action = dialog.action_button();
    CHECK(narrow_cancel.x >= 47.5F);
    CHECK(narrow_cancel.right() <= narrow_action.x);
    CHECK(narrow_action.right() <= narrow.width - 47.5F);
}

TEST_CASE("quit confirm: idle quits immediately through request_quit, palette and title bar") {
    TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 1};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Direct request_quit() (Ctrl+Q / xdg_toplevel close).
    browser.request_quit();
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(quit_calls == 1);

    // Command palette "Quit".
    REQUIRE(run_palette_item(browser, "command:quit"));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(quit_calls == 2);

    // Title bar close button wired to request_quit() (as in main.cpp).
    TitleBar bar{
        {
            .move = [] {},
            .resize = [](nordend::ui::Edge) {},
            .minimize = [] {},
            .toggle_maximized = [] {},
            .window_menu = [](float, float) {},
            .close = [&] { browser.request_quit(); },
        },
        [] {},
        [](nordend::ui::CursorShape) {},
    };
    bar.layout({0.0F, 0.0F, 800.0F, 600.0F});
    const float close_x = 800.0F - 8.0F - 12.0F;
    const float close_y = 18.0F;
    REQUIRE(bar.hit(close_x, close_y).part == TitleBar::Part::close);
    CHECK(bar.pointer(press_left(close_x, close_y)));
    bar.pointer(release_left(close_x, close_y));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(quit_calls == 3);
}

TEST_CASE("quit confirm: active and paused transfers confirm, keep conflict underneath, and stop") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "b.txt"} << "beta";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Start a copy that blocks on the conflict dialog.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    const auto first_status = browser.status_bar().transfer();
    REQUIRE(first_status.has_value());

    // Ctrl+Q / xdg_toplevel close opens quit confirmation above the conflict dialog.
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.conflict_dialog().is_open());
    CHECK(quit_calls == 0);
    CHECK(browser.quit_dialog().title() == "Stop the transfer and quit?");
    if (first_status) {
        CHECK(browser.quit_dialog().detail() == first_status->text);
    }
    CHECK(browser.quit_dialog().action() == "Stop and Quit");
    CHECK(browser.quit_dialog().note() ==
          "Files already done stay where they went; the one in progress is not kept.");

    // Repeating Ctrl+Q or clicking × while open does not quit or duplicate the dialog.
    browser.request_quit();
    CHECK(browser.quit_dialog().is_open());
    CHECK(quit_calls == 0);

    // Enter cancels quit and leaves the conflict dialog underneath untouched.
    const auto now = Browser::Clock::now();
    CHECK(browser.key(key(XKB_KEY_Return), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(browser.conflict_dialog().is_open());
    CHECK(browser.transfers_pending() == 1);
    CHECK(quit_calls == 0);

    // Palette "Quit" also opens the confirmation; Escape cancels and preserves conflict.
    REQUIRE(run_palette_item(browser, "command:quit"));
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(browser.conflict_dialog().is_open());
    CHECK(quit_calls == 0);

    // Queue a second transfer and pause: title uses plural and detail matches paused status bar.
    copy_file(loop, browser, from, "b.txt", to);
    REQUIRE(browser.transfers_pending() == 2);
    browser.toggle_pause_transfer();
    const auto paused_status = browser.status_bar().transfer();
    REQUIRE(paused_status.has_value());
    if (paused_status) {
        CHECK(paused_status->paused);
    }

    // Title bar × triggers the confirmation as well.
    TitleBar bar{
        {
            .move = [] {},
            .resize = [](nordend::ui::Edge) {},
            .minimize = [] {},
            .toggle_maximized = [] {},
            .window_menu = [](float, float) {},
            .close = [&] { browser.request_quit(); },
        },
        [] {},
        [](nordend::ui::CursorShape) {},
    };
    bar.layout({0.0F, 0.0F, 800.0F, 600.0F});
    CHECK(bar.pointer(press_left(800.0F - 20.0F, 18.0F)));
    bar.pointer(release_left(800.0F - 20.0F, 18.0F));
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.quit_dialog().title() == "Stop 2 transfers and quit?");
    if (paused_status) {
        CHECK(browser.quit_dialog().detail() == paused_status->text);
    }
    CHECK(browser.quit_dialog().detail().starts_with("Paused"));
    CHECK(browser.quit_dialog().detail().find("1 more waiting") != std::string::npos);

    // Clicking "Stop and Quit" cancels both the active and queued transfers and calls quit.
    if (auto gl = offscreen(900, 640)) {
        nordend::ui::FontSystem fonts;
        nordend::ui::IconSet icons{fonts};
        nordend::ui::Renderer renderer{fonts};
        const nordend::theme::Palette palette{};
        const Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
        browser.set_window_header(96.0F);
        renderer.begin_frame(900, 640, 1.0F, {});
        browser.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
        CHECK_FALSE(browser.window_drag_at(400.0F, 12.0F));
        CHECK_FALSE(browser.window_drag_at(40.0F, 12.0F));
        const Rect action = browser.quit_dialog().action_button();
        REQUIRE_FALSE(action.empty());
        const float click_x = action.x + (action.width / 2.0F);
        const float click_y = action.y + (action.height / 2.0F);
        CHECK(browser.cursor_at(click_x, click_y) == nordend::ui::CursorShape::pointer);
        browser.pointer(press_left(click_x, click_y), now);
    } else {
        browser.quit_dialog().confirm();
    }
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK_FALSE(browser.conflict_dialog().is_open());
    CHECK(quit_calls == 1);
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
    CHECK_FALSE(fs::exists(to / "b.txt"));
}

TEST_CASE("quit confirm: updates count live and quits automatically when transfers finish") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "c.txt"} << "gamma";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Block on conflict for a.txt, pause the queue, then enqueue a non-conflicting c.txt.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    REQUIRE(browser.transfers_pending() == 2);

    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.quit_dialog().title() == "Stop 2 transfers and quit?");

    // Cancel the active conflicting job: only the paused c.txt remains, title becomes singular.
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));
    CHECK(browser.quit_dialog().is_open());
    CHECK(browser.quit_dialog().title() == "Stop the transfer and quit?");
    CHECK(quit_calls == 0);

    // Resume: c.txt completes on its own while quit_dialog() is open -> dialog closes and quits.
    browser.toggle_pause_transfer();
    REQUIRE(run_until(loop, [&] { return quit_calls == 1; }));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(browser.transfers_pending() == 0);
    CHECK(fs::exists(to / "c.txt"));
}

TEST_CASE("quit confirm: Cancel preserves another open ConfirmDialog underneath") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "c.txt"} << "gamma";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Leave one paused transfer queued with no conflict dialog open.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));
    REQUIRE_FALSE(browser.conflict_dialog().is_open());

    // Another confirmation card is open as well.
    std::optional<bool> other_answer;
    browser.confirm_dialog().open("Delete something?", "1 item", "Delete",
                                  [&](bool confirmed) { other_answer = confirmed; });
    REQUIRE(browser.confirm_dialog().is_open());

    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());

    // Enter cancels quit_dialog() and leaves confirm_dialog() untouched underneath.
    const auto now = Browser::Clock::now();
    CHECK(browser.key(key(XKB_KEY_Return), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(browser.confirm_dialog().is_open());
    CHECK_FALSE(other_answer.has_value());
    CHECK(quit_calls == 0);

    // Next Enter reaches the underlying confirm_dialog() (whose default is action).
    CHECK(browser.key(key(XKB_KEY_Return), now));
    CHECK_FALSE(browser.confirm_dialog().is_open());
    CHECK(other_answer == std::optional<bool>{true});

    // Clean up the pending paused transfer before teardown.
    browser.request_quit();
    browser.quit_dialog().confirm();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
}

TEST_CASE("quit confirm: detail matches status bar before first transfer progress") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Immediately after paste(), before the loop delivers any transfer_progress callback.
    copy_file(loop, browser, from, "a.txt", to);
    const auto status = browser.status_bar().transfer();
    REQUIRE(status.has_value());
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    if (status) {
        CHECK(browser.quit_dialog().detail() == status->text);
        CHECK(status->text == "Getting ready to copy…");
    }

    browser.quit_dialog().confirm();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
}

TEST_CASE("quit confirm: pick mode confirms Escape, PickBar cancel and accept while transferring") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "c.txt"} << "gamma";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    std::optional<Browser::Picked> picked;
    int pick_cancels = 0;
    browser.set_pick(
        Browser::Pick{}, [&](Browser::Picked p) { picked = std::move(p); },
        [&] { ++pick_cancels; });
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Leave one paused transfer queued with no conflict dialog open.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));
    REQUIRE_FALSE(browser.conflict_dialog().is_open());

    open_folder(loop, browser, from);
    browser.details().folder()->select_name("a.txt");
    const auto now = Browser::Clock::now();

    // Escape in --pick asks first; Enter cancels and stays in the chooser.
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(pick_cancels == 0);
    CHECK(browser.key(key(XKB_KEY_Return), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(pick_cancels == 0);
    CHECK(browser.transfers_pending() == 1);

    // Accepting a choice asks first; Cancel stays in the chooser.
    browser.accept_pick();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK_FALSE(picked.has_value());
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK_FALSE(picked.has_value());

    // Confirming "Stop and Quit" on accept_pick() cancels the transfer and delivers the pick.
    browser.accept_pick();
    REQUIRE(browser.quit_dialog().is_open());
    browser.quit_dialog().confirm();
    CHECK_FALSE(browser.quit_dialog().is_open());
    REQUIRE(picked.has_value());
    if (picked) {
        CHECK(picked->paths == std::vector<fs::path>{from / "a.txt"});
    }
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));

    // Same for cancelling via PickBar Cancel button (or Escape without GL) + "Stop and Quit".
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));
    if (auto gl = offscreen(900, 640)) {
        nordend::ui::FontSystem fonts;
        nordend::ui::IconSet icons{fonts};
        nordend::ui::Renderer renderer{fonts};
        const nordend::theme::Palette palette{};
        const Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
        renderer.begin_frame(900, 640, 1.0F, {});
        browser.draw(renderer, bounds, palette, icons, now);
        renderer.end_frame();
        // Find the PickBar's Cancel button (second-to-last clickable span on the bar).
        float bar_y = -1.0F;
        for (int yi = 638; yi >= 500; yi -= 2) {
            const auto y = static_cast<float>(yi);
            if (browser.pick_bar().claims(450.0F, y)) {
                bar_y = y - 16.0F;
                break;
            }
        }
        REQUIRE(bar_y > 0.0F);
        std::vector<float> button_centers;
        bool inside = false;
        float span_start = 0.0F;
        for (int xi = 450; xi < 900; xi += 2) {
            const auto x = static_cast<float>(xi);
            const bool hit = browser.pick_bar().clickable_at(x, bar_y);
            if (hit && !inside) {
                span_start = x;
                inside = true;
            } else if (!hit && inside) {
                button_centers.push_back((span_start + x) / 2.0F);
                inside = false;
            }
        }
        REQUIRE(button_centers.size() >= 2);
        const float cancel_x = button_centers.at(button_centers.size() - 2);
        browser.pointer(press_left(cancel_x, bar_y), now);
        browser.pointer(release_left(cancel_x, bar_y), now);
    } else {
        CHECK(browser.key(key(XKB_KEY_Escape), now));
    }
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(pick_cancels == 0);
    browser.quit_dialog().confirm();
    CHECK(pick_cancels == 1);
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
}

TEST_CASE("quit confirm: Stop and Quit resets pending erase") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "c.txt"} << "gamma";
    std::ofstream{from / "keep.txt"} << "precious";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    int quit_calls = 0;
    browser.set_quit_handler([&] { ++quit_calls; });
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Queue a paused transfer so quit asks.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));

    // Start permanent delete planning (opens confirm_dialog() and sets erase_).
    open_folder(loop, browser, from);
    browser.details().folder()->select_name("keep.txt");
    browser.erase();
    REQUIRE(browser.confirm_dialog().is_open());

    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    browser.quit_dialog().confirm();
    CHECK(quit_calls == 1);
    CHECK_FALSE(browser.confirm_dialog().is_open());
    REQUIRE(
        run_until(loop, [&] { return browser.transfers_pending() == 0 && !browser.loading(); }));
    CHECK_FALSE(browser.confirm_dialog().is_open());
    CHECK(fs::exists(from / "keep.txt"));
}

TEST_CASE("transfer queue: late conflict ask posted before cancel_all is ignored") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "b.txt"} << "beta";
    std::ofstream{to / "a.txt"} << "taken-a";
    std::ofstream{to / "b.txt"} << "taken-b";

    EventLoop loop;
    int ask_calls = 0;
    int done_calls = 0;
    std::function<void(nordend::fs::Resolution)> pending_answer;
    nordend::fs::TransferQueue queue{
        loop,
        [](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
           const nordend::fs::TransferProgress&) {},
        [&](const nordend::fs::Conflict&, std::function<void(nordend::fs::Resolution)> answer) {
            ++ask_calls;
            pending_answer = std::move(answer);
        },
        [&](nordend::fs::TransferId, const nordend::fs::TransferRequest&,
            const nordend::fs::TransferResult&) { ++done_calls; },
    };

    queue.submit({
        .kind = nordend::fs::TransferKind::copy,
        .source = from,
        .names = {"a.txt", "b.txt"},
        .destination = to,
        .force_copy = false,
    });
    REQUIRE(run_until(loop, [&] { return ask_calls == 1; }));
    REQUIRE(pending_answer != nullptr);

    // Answer skip so the worker advances to b.txt and posts the second conflict ask while the loop
    // is not running, wait until that post is queued, then cancel_all() before the loop drains it.
    pending_answer(nordend::fs::Resolution::skip);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!queue.awaiting_answer() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(queue.awaiting_answer());
    queue.cancel_all();
    REQUIRE(run_until(loop, [&] { return done_calls == 1; }));
    CHECK(ask_calls == 1);
}

TEST_CASE("quit confirm: Escape closes quit dialog before cancelling drag") {
    auto gl = offscreen(900, 640);
    if (!gl) {
        return;
    }
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "c.txt"} << "gamma";
    std::ofstream{to / "a.txt"} << "taken";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    int dnd_cancelled = 0;
    nordend::views::DragAndDrop dnd;
    dnd.start = [](const std::vector<nordend::views::DragAndDrop::Format>&) {};
    dnd.cancel = [&] { ++dnd_cancelled; };
    browser.set_drag_and_drop(std::move(dnd));
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    // Leave one paused transfer queued with no conflict dialog open.
    copy_file(loop, browser, from, "a.txt", to);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.toggle_pause_transfer();
    copy_file(loop, browser, from, "c.txt", to);
    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 1; }));

    open_folder(loop, browser, from);
    nordend::ui::FontSystem fonts;
    nordend::ui::IconSet icons{fonts};
    nordend::ui::Renderer renderer{fonts};
    const nordend::theme::Palette palette{};
    const Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
    const auto now = Browser::Clock::now();
    renderer.begin_frame(900, 640, 1.0F, {});
    browser.draw(renderer, bounds, palette, icons, now);
    renderer.end_frame();

    // Find a point on "a.txt" in the details view and start dragging it.
    float row_x = -1.0F;
    float row_y = -1.0F;
    for (int yi = 0; yi < 640 && row_x < 0.0F; yi += 4) {
        for (int xi = 0; xi < 900; xi += 8) {
            const auto x = static_cast<float>(xi);
            const auto y = static_cast<float>(yi);
            const auto hit = browser.details().hit(x, y);
            if (hit && hit->entry && hit->on_item &&
                hit->folder->entries().at(*hit->entry).name == "a.txt") {
                row_x = x;
                row_y = y;
                break;
            }
        }
    }
    REQUIRE(row_x >= 0.0F);
    browser.pointer(motion(row_x, row_y), now);
    browser.pointer(press_left(row_x, row_y), now);
    browser.pointer(motion(row_x + 14.0F, row_y + 4.0F), now);
    REQUIRE(browser.dragging());

    // Open quit confirmation while dragging: first Escape cancels the dialog, second cancels drag.
    browser.request_quit();
    REQUIRE(browser.quit_dialog().is_open());
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(browser.quit_dialog().is_open());
    CHECK(browser.dragging());
    CHECK(dnd_cancelled == 0);

    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(browser.dragging());
    CHECK(dnd_cancelled == 1);

    browser.request_quit();
    browser.quit_dialog().confirm();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
}

TEST_CASE("confirm dialog: queues questions, closes only its own and answers false on close") {
    ConfirmDialog dialog{[] {}};
    std::vector<std::pair<int, bool>> answers;

    const ConfirmDialog::Id first = dialog.open("Delete keep.txt?", "Adding up…", "Delete",
                                                [&](bool ok) { answers.emplace_back(1, ok); });
    const ConfirmDialog::Id second = dialog.open("Extract bomb.tar.gz?", "1.5 GB", "Extract",
                                                 [&](bool ok) { answers.emplace_back(2, ok); });
    const ConfirmDialog::Id third = dialog.open("Reset settings?", "All keys", "Reset",
                                                [&](bool ok) { answers.emplace_back(3, ok); });

    // First stays on screen; second and third wait in order.
    CHECK(dialog.is_open());
    CHECK(dialog.title() == "Delete keep.txt?");

    // Updating a queued question's detail leaves the shown one intact.
    dialog.set_detail(second, "2.0 GB");
    CHECK(dialog.detail() == "Adding up…");

    // Closing a queued question answers false only to it and leaves the shown one open.
    dialog.close(third);
    CHECK(dialog.is_open());
    CHECK(dialog.title() == "Delete keep.txt?");
    CHECK(answers == std::vector<std::pair<int, bool>>{{3, false}});

    // Closing the shown question answers false and advances to the queued one with its new detail.
    dialog.close(first);
    CHECK(dialog.is_open());
    CHECK(dialog.title() == "Extract bomb.tar.gz?");
    CHECK(dialog.detail() == "2.0 GB");
    CHECK(answers == std::vector<std::pair<int, bool>>{{3, false}, {1, false}});

    // Closing all questions answers false to every remaining one.
    const ConfirmDialog::Id fourth = dialog.open("Replace a.txt?", "Already there", "Replace",
                                                 [&](bool ok) { answers.emplace_back(4, ok); });
    (void)fourth;
    dialog.close();
    CHECK_FALSE(dialog.is_open());
    CHECK(answers ==
          std::vector<std::pair<int, bool>>{{3, false}, {1, false}, {2, false}, {4, false}});
}

TEST_CASE("confirm dialog: Enter repeat is ignored and queued questions default to cancel") {
    ConfirmDialog dialog{[] {}};
    std::vector<std::pair<int, bool>> answers;

    // A question opened on an empty queue keeps Default::action and the Enter hint.
    dialog.open("Delete keep.txt?", "1 item", "Delete",
                [&](bool ok) { answers.emplace_back(1, ok); });
    dialog.open("Extract bomb.tar.gz?", "2.0 GB", "Extract",
                [&](bool ok) { answers.emplace_back(2, ok); });
    dialog.open("Replace a.txt?", "Already there", "Replace",
                [&](bool ok) { answers.emplace_back(3, ok); });

    CHECK(dialog.default_button() == ConfirmDialog::Default::action);
    CHECK(dialog.action_label() == "Delete   ↵");

    // Held Enter (repeat = true) is swallowed without confirming either question.
    constexpr std::array<xkb_keysym_t, 2> enter_keys{XKB_KEY_Return, XKB_KEY_KP_Enter};
    for (const xkb_keysym_t sym : enter_keys) {
        KeyEvent held = key(sym);
        held.repeat = true;
        CHECK(dialog.key(held));
        CHECK(dialog.is_open());
        CHECK(dialog.title() == "Delete keep.txt?");
        CHECK(answers.empty());
    }

    // Pressing Enter confirms the first question and promotes the second with Default::cancel.
    CHECK(dialog.key(key(XKB_KEY_Return)));
    CHECK(answers == std::vector<std::pair<int, bool>>{{1, true}});
    REQUIRE(dialog.is_open());
    CHECK(dialog.title() == "Extract bomb.tar.gz?");
    CHECK(dialog.default_button() == ConfirmDialog::Default::cancel);
    CHECK(dialog.action_label() == "Extract");
    CHECK(dialog.action_label().find("↵") == std::string::npos);

    // A second Enter now cancels the promoted question instead of confirming it, and promotes the
    // third with Default::cancel too.
    CHECK(dialog.key(key(XKB_KEY_Return)));
    CHECK(answers == std::vector<std::pair<int, bool>>{{1, true}, {2, false}});
    REQUIRE(dialog.is_open());
    CHECK(dialog.title() == "Replace a.txt?");
    CHECK(dialog.default_button() == ConfirmDialog::Default::cancel);
    CHECK(dialog.action_label() == "Replace");

    // Clicking the action button still confirms a promoted question.
    if (auto gl = offscreen(900, 640)) {
        nordend::ui::FontSystem fonts;
        nordend::ui::Renderer renderer{fonts};
        const nordend::theme::Palette palette{};
        const Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
        renderer.begin_frame(900, 640, 1.0F, {});
        dialog.draw(renderer, bounds, palette);
        renderer.end_frame();
        const Rect action_rect = dialog.action_button();
        REQUIRE_FALSE(action_rect.empty());
        dialog.pointer(
            press_left(action_rect.x + (action_rect.width / 2.0F), action_rect.y + 10.0F));
    } else {
        dialog.confirm();
    }
    CHECK_FALSE(dialog.is_open());
    CHECK(answers == std::vector<std::pair<int, bool>>{{1, true}, {2, false}, {3, true}});

    // Once the queue is empty again, a freshly opened question keeps Default::action.
    dialog.open("Delete lone.txt?", "1 item", "Delete",
                [&](bool ok) { answers.emplace_back(4, ok); });
    CHECK(dialog.default_button() == ConfirmDialog::Default::action);
    CHECK(dialog.action_label() == "Delete   ↵");
    CHECK(dialog.key(key(XKB_KEY_KP_Enter)));
    CHECK_FALSE(dialog.is_open());
    CHECK(answers ==
          std::vector<std::pair<int, bool>>{{1, true}, {2, false}, {3, true}, {4, true}});
}

TEST_CASE("browser: archive extraction question queues behind delete confirmation") {
    const TempDir dir;
    if (fs::space(dir.path).available <= nordend::fs::kAskAbove + (64ULL << 20U)) {
        return;
    }

    struct RestoreTrash {
        nordend::fs::TrashSources saved;

        ~RestoreTrash() { nordend::fs::set_trash_sources(saved); }
    };

    const RestoreTrash restore_trash{nordend::fs::trash_sources()};
    nordend::fs::set_trash_sources(
        {.home = dir.path / "Trash", .tops = std::vector<fs::path>{}, .uid = ::geteuid()});
    std::ofstream{dir.path / "keep.txt"} << "keep";
    std::ofstream{dir.path / "bomb.tar.gz"} << "tiny-pack!";

    struct RestoreLister {
        ~RestoreLister() {
            nordend::archive::set_lister(
                [](const fs::path& path, const nordend::archive::Limits& limits) {
                    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                    if (fd < 0) {
                        return nordend::archive::Listing{
                            .format = nordend::archive::Format::unknown,
                            .failure = nordend::archive::Failure::unreadable,
                            .detail = "it could not be opened",
                            .entries = {}};
                    }
                    nordend::archive::Listing listing = nordend::formats::archive::list(fd, limits);
                    ::close(fd);
                    return listing;
                });
        }
    };

    const RestoreLister restore_lister;
    nordend::archive::set_lister([](const fs::path& /*path*/, const nordend::archive::Limits&) {
        nordend::archive::Entry big;
        big.path = "big.bin";
        big.type = nordend::archive::Type::file;
        big.size = nordend::fs::kAskAbove + 4096;
        big.packed = 10;
        return nordend::archive::Listing{.format = nordend::archive::Format::tar_gzip,
                                         .failure = nordend::archive::Failure::none,
                                         .detail = {},
                                         .entries = {std::move(big)}};
    });

    EventLoop loop;
    WorkerPool pool{loop, 4};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {},
    };
    browser.set_home_trash(dir.path / "Trash");
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().focused_folder()->select_name("keep.txt");

    // Start permanent delete first, then trigger an archive size question while delete is open.
    const auto now = Browser::Clock::now();
    browser.key(key(XKB_KEY_Delete, {.shift = true}), now);
    REQUIRE(browser.confirm_dialog().is_open());
    CHECK(browser.confirm_dialog().title().starts_with("Delete"));

    browser.extract_here(dir.path / "bomb.tar.gz");
    // Wait until the extraction question is queued behind the delete card.
    REQUIRE(run_until(loop, [&] {
        return browser.confirm_dialog().detail() != "Adding up the size…" &&
               browser.confirm_dialog().pending_count() == 2;
    }));
    CHECK(browser.confirm_dialog().title().starts_with("Delete"));

    // Escape cancels the delete (keep.txt stays) and brings the queued extraction question up.
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK(fs::exists(dir.path / "keep.txt"));
    REQUIRE(browser.confirm_dialog().is_open());
    CHECK(browser.confirm_dialog().title().starts_with("Extract"));

    // Empty-trash planning finishing empty while Extract is open must not close Extract.
    browser.empty_trash();
    REQUIRE(run_until(
        loop, [&] { return browser.status_bar().message() == "The trash is empty already"; }));
    CHECK(browser.confirm_dialog().is_open());
    CHECK(browser.confirm_dialog().title().starts_with("Extract"));

    // Escape cancels the extraction cleanly without hanging the transfer queue.
    CHECK(browser.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(browser.confirm_dialog().is_open());
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
    CHECK(fs::exists(dir.path / "keep.txt"));
}
