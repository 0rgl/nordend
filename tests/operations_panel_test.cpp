#include "nordend/views/operations_panel.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/status_bar.hpp"
#include "rename_probe.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::fs::TransferId;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::ui::PointerButton;
using nordend::ui::PointerEvent;
using nordend::views::ActiveOperation;
using nordend::views::Browser;
using nordend::views::FinishedOperation;
using nordend::views::OperationsPanel;
using nordend::views::OperationsSnapshot;
using nordend::views::QueuedOperation;
using nordend::views::StatusBar;
using nordend::views::TransferStatus;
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

PointerEvent click(float x, float y) {
    PointerEvent event;
    event.kind = PointerEvent::Kind::press;
    event.button = PointerButton::left;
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

}  // namespace

TEST_CASE("operations panel: keyboard controls and snapshot updates") {
    int pause_calls = 0;
    std::vector<TransferId> cancelled;
    int cleared = 0;
    OperationsPanel panel{{.redraw = [] {},
                           .toggle_pause = [&] { ++pause_calls; },
                           .cancel = [&](TransferId id) { cancelled.push_back(id); },
                           .clear_recent = [&] { ++cleared; }}};
    CHECK_FALSE(panel.is_open());
    panel.open();
    CHECK(panel.is_open());

    // Space without an active transfer does nothing.
    const auto now = OperationsPanel::Clock::now();
    CHECK(panel.key(key(XKB_KEY_space), now));
    CHECK(pause_calls == 0);

    panel.set_snapshot(OperationsSnapshot{
        .active = ActiveOperation{.id = 7,
                                  .title = "Copying 2 items → Dest",
                                  .detail = "1 of 2 MB",
                                  .fraction = 0.5F,
                                  .paused = false},
        .queued = {QueuedOperation{.id = 8, .title = "Moving 1 item → Archive"}},
        .recent = {FinishedOperation{.title = "Deleting 1 item", .status = "Done", .error = false}},
    });
    CHECK(panel.key(key(XKB_KEY_space), now));
    CHECK(panel.key(key(XKB_KEY_p), now));
    CHECK(pause_calls == 2);

    // Escape closes the card.
    CHECK(panel.key(key(XKB_KEY_Escape), now));
    CHECK_FALSE(panel.is_open());
    CHECK_FALSE(panel.key(key(XKB_KEY_Escape), now));
}

TEST_CASE("operations panel and status bar: pointer clicks hit pause, cancel, clear and open") {
    auto gl = offscreen(900, 640);
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::IconSet icons{fonts};
    nordend::ui::Renderer renderer{fonts};
    const nordend::theme::Palette palette{};

    // OperationsPanel: click outside closes, click buttons fires callbacks.
    int pause_calls = 0;
    std::vector<TransferId> cancelled;
    int cleared = 0;
    OperationsPanel panel{{.redraw = [] {},
                           .toggle_pause = [&] { ++pause_calls; },
                           .cancel = [&](TransferId id) { cancelled.push_back(id); },
                           .clear_recent = [&] { ++cleared; }}};
    panel.set_snapshot(OperationsSnapshot{
        .active = ActiveOperation{.id = 10,
                                  .title = "Copying 3 items → Photos",
                                  .detail = "1.0 of 2.0 GB",
                                  .fraction = 0.5F,
                                  .paused = false},
        .queued = {QueuedOperation{.id = 11, .title = "Moving 2 items → Archive"}},
        .recent = {FinishedOperation{.title = "Creating 1 link → Here", .status = "Done"}},
    });
    panel.open();

    const auto now = OperationsPanel::Clock::now();
    const nordend::ui::Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
    renderer.begin_frame(900, 640, 1.0F, {});
    panel.draw(renderer, bounds, palette, icons, now);
    renderer.end_frame();
    REQUIRE_FALSE(panel.card_area().empty());

    // Clicking outside the card closes it.
    panel.pointer(click(5.0F, 5.0F), now);
    CHECK_FALSE(panel.is_open());

    // Reopen, draw, and locate the clickable buttons inside the card by scanning its rows.
    panel.open();
    renderer.begin_frame(900, 640, 1.0F, {});
    panel.draw(renderer, bounds, palette, icons, now);
    renderer.end_frame();

    // Find every clickable horizontal span inside list_area() (Pause, Cancel active, Cancel
    // queued, Clear recent).
    const nordend::ui::Rect list = panel.list_area();
    std::vector<std::pair<float, float>> hits;
    for (int yi = static_cast<int>(list.y) + 4; yi < static_cast<int>(list.bottom()); yi += 8) {
        const auto y = static_cast<float>(yi);
        bool in_hit = false;
        for (int xi = static_cast<int>(list.x) + 10; xi < static_cast<int>(list.right()) - 10;
             xi += 6) {
            const auto x = static_cast<float>(xi);
            const bool clickable = panel.clickable_at(x, y);
            if (clickable && !in_hit) {
                // Skip rows that belong to a button we already recorded at a close y.
                const bool near_prev = std::ranges::any_of(hits, [&](const auto& pt) {
                    return std::abs(pt.first - x) < 40.0F && std::abs(pt.second - y) < 30.0F;
                });
                if (!near_prev) {
                    hits.emplace_back(x + 8.0F, y);
                }
            }
            in_hit = clickable;
        }
    }
    REQUIRE(hits.size() == 4);
    for (const auto& [x, y] : hits) {
        panel.pointer(click(x, y), now);
    }
    CHECK(pause_calls == 1);
    CHECK(cancelled == std::vector<TransferId>{10, 11});
    CHECK(cleared == 1);

    // StatusBar: clicking Pause/Resume and clicking the transfer text fire their handlers.
    TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 1};
    DirectoryWatcher watcher{loop};
    nordend::views::Folder folder{loop, pool, watcher, MimeDatabase::load(), dir.path, [] {}};
    REQUIRE(run_until(loop, [&] { return !folder.model().loading(); }));

    int bar_pause = 0;
    int bar_cancel = 0;
    int bar_open = 0;
    StatusBar bar{loop, pool, [] {}, [](std::size_t) {}, [] {}};
    bar.set_cancel_handler([&] { ++bar_cancel; });
    bar.set_pause_handler([&] { ++bar_pause; });
    bar.set_operations_handler([&] { ++bar_open; });
    bar.set_transfer(TransferStatus{.text = "Copying 5 items", .fraction = 0.4F, .paused = false});

    const nordend::ui::Rect bar_bounds{0.0F, 610.0F, 900.0F, StatusBar::kHeight};
    renderer.begin_frame(900, 640, 1.0F, {});
    bar.draw(renderer, bar_bounds, palette, icons, folder, 0);
    renderer.end_frame();

    // Transfer text on the left opens the operations panel.
    CHECK(bar.clickable_at(40.0F, 625.0F));
    bar.pointer(click(40.0F, 625.0F));
    CHECK(bar_open == 1);

    // Find Pause button (left of Shift+Esc and cancel ×): scan left-to-right past the transfer
    // text gap.
    float pause_x = -1.0F;
    bool left_transfer = false;
    for (int xi = 40; xi < 760; xi += 4) {
        const auto x = static_cast<float>(xi);
        const bool hit = bar.clickable_at(x, 625.0F);
        if (!hit) {
            left_transfer = true;
        } else if (left_transfer) {
            pause_x = x + 6.0F;
            break;
        }
    }
    REQUIRE(pause_x > 0.0F);
    bar.pointer(click(pause_x, 625.0F));
    CHECK(bar_pause == 1);
    CHECK(bar_cancel == 0);
}

TEST_CASE("browser: operations panel tracks finished transfers and undo survives queued cancel") {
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
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);  // after open: a mode needs a folder
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    REQUIRE(browser.details().folder());

    // Copy a.txt into to/ (hits conflict, pauses in dialog), then queue b.txt into to/.
    browser.details().folder()->select_name("a.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));

    // Queue a second copy (b.txt -> to/) while the first waits on its conflict dialog.
    browser.open(from);
    REQUIRE(run_until(loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == from &&
               !browser.details().folder()->model().loading();
    }));
    browser.details().folder()->select_name("b.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == to &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();

    browser.open_operations();
    REQUIRE(browser.operations_panel().is_open());
    REQUIRE(browser.operations_panel().snapshot().active.has_value());
    REQUIRE(browser.operations_panel().snapshot().queued.size() == 1);
    const TransferId queued_id = browser.operations_panel().snapshot().queued.at(0).id;

    // Cancel the queued transfer while the first transfer still waits on its conflict dialog.
    browser.cancel_transfer(queued_id);
    REQUIRE(run_until(loop, [&] {
        return browser.operations_panel().snapshot().queued.empty() &&
               browser.operations_panel().snapshot().recent.size() == 1;
    }));
    CHECK(browser.conflict_dialog().is_open());  // active job's dialog is untouched
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Cancelled");

    // Close the operations panel, answer Keep Both (Enter) on the first transfer, and verify undo
    // still undoes the first copy cleanly.
    browser.operations_panel().close();
    browser.key(key(XKB_KEY_Return), Browser::Clock::now());  // Keep Both
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(fs::exists(to / "a 2.txt"));
    CHECK_FALSE(fs::exists(to / "b.txt"));
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 2);
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Done");

    // Ctrl+Z undoes a 2.txt cleanly.
    browser.key(key(XKB_KEY_z, {.ctrl = true}), Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK_FALSE(fs::exists(to / "a 2.txt"));
}

TEST_CASE("browser: closed operations panel skips progress syncs and refreshes on open") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{to / "a.txt"} << "taken";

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
    REQUIRE(browser.details().folder());

    // Start a transfer while the operations panel is closed.
    browser.details().folder()->select_name("a.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE_FALSE(browser.operations_panel().is_open());
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));

    const auto status = browser.status_bar().transfer();
    REQUIRE(status.has_value());
    // transfer_progress() updated the status bar without rebuilding the closed panel's snapshot.
    const auto stale = browser.operations_panel().snapshot().active;
    REQUIRE(stale.has_value());
    if (status && stale) {
        CHECK(status->text != stale->detail);
    }

    // Opening the panel syncs it immediately to the live transfer state.
    browser.open_operations();
    REQUIRE(browser.operations_panel().is_open());
    const auto opened = browser.operations_panel().snapshot().active;
    REQUIRE(opened.has_value());
    if (status && opened) {
        CHECK(opened->detail == status->text);
    }

    // While open, pause and cancel still update the panel live.
    browser.toggle_pause_transfer();
    const auto paused = browser.operations_panel().snapshot().active;
    REQUIRE(paused.has_value());
    if (paused) {
        CHECK(paused->paused);
        CHECK(paused->detail.starts_with("Paused"));
    }

    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return browser.transfers_pending() == 0; }));
    CHECK_FALSE(browser.operations_panel().snapshot().active.has_value());
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Cancelled");
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
}

namespace {

std::string read_text(const fs::path& file) {
    std::string text;
    std::getline(std::ifstream{file}, text);
    return text;
}

bool has_palette_command(Browser& browser, std::string_view id) {
    const auto items = browser.palette_items();
    return std::ranges::any_of(items, [id](const auto& item) { return item.id == id; });
}

void run_palette_command(Browser& browser, std::string_view id) {
    const auto items = browser.palette_items();
    const auto it = std::ranges::find(items, id, &nordend::views::PaletteItem::id);
    REQUIRE(it != items.end());
    REQUIRE(it->action);
    it->action();
}

}  // namespace

TEST_CASE("operations panel: retry button appears only for retryable recent rows and fires") {
    auto gl = offscreen(900, 640);
    if (!gl) {
        return;
    }
    nordend::ui::FontSystem fonts;
    nordend::ui::IconSet icons{fonts};
    nordend::ui::Renderer renderer{fonts};
    const nordend::theme::Palette palette{};

    std::vector<std::uint64_t> retried;
    int cleared = 0;
    OperationsPanel panel{{.redraw = [] {},
                           .toggle_pause = [] {},
                           .cancel = [](TransferId) {},
                           .clear_recent = [&] { ++cleared; },
                           .retry = [&](std::uint64_t id) { retried.push_back(id); }}};
    panel.set_snapshot(OperationsSnapshot{
        .active = std::nullopt,
        .queued = {},
        .recent =
            {
                FinishedOperation{.title = "Copying 2 items → Very Long Destination Folder Name",
                                  .status = "Very long error status text: Permission denied",
                                  .error = true,
                                  .retry_id = 42,
                                  .retry_count = 1},
                FinishedOperation{.title = "Copying 1 item → Done", .status = "Done"},
                FinishedOperation{.title = "Moving 5 items → Archive",
                                  .status = "Permission denied",
                                  .error = true,
                                  .retry_id = 99,
                                  .retry_count = 3},
            },
    });
    panel.open();

    const auto now = OperationsPanel::Clock::now();
    const nordend::ui::Rect bounds{0.0F, 0.0F, 900.0F, 640.0F};
    renderer.begin_frame(900, 640, 1.0F, {});
    panel.draw(renderer, bounds, palette, icons, now);
    renderer.end_frame();

    const nordend::ui::Rect list = panel.list_area();
    const auto find_button_x = [&](float y) -> std::optional<float> {
        for (int xi = static_cast<int>(list.x) + 10; xi < static_cast<int>(list.right()) - 10;
             xi += 4) {
            const auto x = static_cast<float>(xi);
            if (panel.clickable_at(x, y)) {
                return x + 8.0F;
            }
        }
        return std::nullopt;
    };
    const float clear_y = list.y + 10.0F;
    const float row0_y = list.y + 26.0F + 22.0F;
    const float row1_y = list.y + 26.0F + 44.0F + 22.0F;
    const float row2_y = list.y + 26.0F + 88.0F + 22.0F;

    const std::optional<float> clear_x = find_button_x(clear_y);
    const std::optional<float> row0_x = find_button_x(row0_y);
    const std::optional<float> row1_x = find_button_x(row1_y);
    const std::optional<float> row2_x = find_button_x(row2_y);
    REQUIRE(clear_x.has_value());
    REQUIRE(row0_x.has_value());
    CHECK_FALSE(row1_x.has_value());
    REQUIRE(row2_x.has_value());

    panel.pointer(click(*clear_x, clear_y), now);
    panel.pointer(click(*row0_x, row0_y), now);
    panel.pointer(click(*row2_x, row2_y), now);
    CHECK(cleared == 1);
    CHECK(retried == std::vector<std::uint64_t>{42, 99});
}

TEST_CASE("browser: retry copies only failed files, updates palette and ignores double click") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "ok.txt"} << "good";
    std::ofstream{from / "bad.txt"} << "locked";
    fs::permissions(from / "bad.txt", fs::perms::none);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));

    browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now());
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    fs::permissions(from / "bad.txt", fs::perms::owner_all);
    CHECK(read_text(to / "ok.txt") == "good");
    CHECK_FALSE(fs::exists(to / "bad.txt"));

    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    const FinishedOperation first = browser.operations_panel().snapshot().recent.at(0);
    CHECK(first.error);
    CHECK(first.retry_id != 0);
    CHECK(first.retry_count == 1);
    CHECK(has_palette_command(browser, "command:retry_failed"));

    // Edit ok.txt in destination to prove retry touches only bad.txt and asks no conflict.
    std::ofstream{to / "ok.txt"} << "edited";

    // Trigger retry via its id; button disappears immediately and a second click does nothing.
    browser.retry_operation(first.retry_id);
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_count == 0);
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
    browser.retry_operation(first.retry_id);

    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK_FALSE(browser.conflict_dialog().is_open());
    CHECK(read_text(to / "ok.txt") == "edited");
    CHECK(read_text(to / "bad.txt") == "locked");
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 2);
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Done");
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
}

TEST_CASE("browser: retry command works from palette also in pick mode") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "bad.txt"} << "secret";
    fs::permissions(from / "bad.txt", fs::perms::none);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    browser.details().folder()->select_name("bad.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    fs::permissions(from / "bad.txt", fs::perms::owner_all);
    REQUIRE(has_palette_command(browser, "command:retry_failed"));

    run_palette_command(browser, "command:retry_failed");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(read_text(to / "bad.txt") == "secret");
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));

    // In --pick mode the palette also offers and runs Retry Failed Files.
    fs::remove(to / "bad.txt");
    fs::permissions(from / "bad.txt", fs::perms::none);
    browser.set_pick(Browser::Pick{}, [](Browser::Picked) {}, [] {});
    browser.open(from);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.details().folder()->select_name("bad.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    fs::permissions(from / "bad.txt", fs::perms::owner_all);
    REQUIRE(browser.operations_panel().snapshot().recent.at(0).retry_id != 0);
    REQUIRE(has_palette_command(browser, "command:retry_failed"));
    run_palette_command(browser, "command:retry_failed");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(read_text(to / "bad.txt") == "secret");
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
}

TEST_CASE("browser: refused retry can be retried again; cancelled retry has no button") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    const fs::path saved = dir.path / "to-saved";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "b.txt"} << "beta";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
        browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now());
        browser.take_selection(true);
        browser.open(to);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.paste();
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }

    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    const std::uint64_t first_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(first_id != 0);
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_count == 2);

    // Hide destination so the retry is refused.
    fs::rename(to, saved);
    browser.retry_operation(first_id);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 2);
    CHECK(browser.operations_panel().snapshot().recent.at(1).retry_id == 0);
    const FinishedOperation refused = browser.operations_panel().snapshot().recent.at(0);
    CHECK(refused.error);
    REQUIRE(refused.retry_id != 0);
    CHECK(refused.retry_count == 2);
    CHECK(has_palette_command(browser, "command:retry_failed"));

    // Restore destination and retry again: succeeds.
    fs::rename(saved, to);
    browser.refresh_current_folder();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.retry_operation(refused.retry_id);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(read_text(to / "a.txt") == "alpha");
    CHECK(read_text(to / "b.txt") == "beta");
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));

    // Now test cancelling a queued retry: block the queue on a conflict, queue a retry, cancel it.
    std::ofstream{from / "blocker.txt"} << "new";
    std::ofstream{to / "blocker.txt"} << "old";
    std::ofstream{from / "c.txt"} << "gamma";
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
        browser.open(from);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.details().folder()->select_name("c.txt");
        browser.take_selection(true);
        browser.open(to);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.paste();
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }
    const std::uint64_t retry_c = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_c != 0);

    browser.open(from);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.details().folder()->select_name("blocker.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.paste();
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));

    browser.retry_operation(retry_c);
    REQUIRE(
        run_until(loop, [&] { return browser.operations_panel().snapshot().queued.size() == 1; }));
    const TransferId queued_retry = browser.operations_panel().snapshot().queued.at(0).id;
    browser.cancel_transfer(queued_retry);
    REQUIRE(run_until(loop, [&] { return browser.operations_panel().snapshot().queued.empty(); }));
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Cancelled");
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));

    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
}

TEST_CASE("browser: Clear frees retry list and destroying Browser during retry prep is safe") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "alpha";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};

    {
        Browser browser{
            loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
        browser.set_home_trash(dir.path / "Trash");
        browser.open(from);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
            browser.details().folder()->select_name("a.txt");
            browser.take_selection(true);
            browser.open(to);
            REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
            browser.paste();
            REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        }
        const std::uint64_t saved_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(saved_id != 0);
        REQUIRE(has_palette_command(browser, "command:retry_failed"));

        // Clear via the operations panel button if OpenGL is available, or verify snapshot clear.
        auto gl = offscreen(900, 640);
        if (gl) {
            nordend::ui::FontSystem fonts;
            nordend::ui::IconSet icons{fonts};
            nordend::ui::Renderer renderer{fonts};
            const nordend::theme::Palette palette{};
            browser.open_operations();
            const auto now = OperationsPanel::Clock::now();
            renderer.begin_frame(900, 640, 1.0F, {});
            browser.operations_panel().draw(renderer, {0.0F, 0.0F, 900.0F, 640.0F}, palette, icons,
                                            now);
            renderer.end_frame();
            // Click the first button inside list_area() (Clear in Recent section header).
            const nordend::ui::Rect list = browser.operations_panel().list_area();
            bool clicked = false;
            for (int yi = static_cast<int>(list.y) + 4;
                 yi < static_cast<int>(list.bottom()) && !clicked; yi += 6) {
                for (int xi = static_cast<int>(list.x) + 10;
                     xi < static_cast<int>(list.right()) - 10 && !clicked; xi += 6) {
                    if (browser.operations_panel().clickable_at(static_cast<float>(xi),
                                                                static_cast<float>(yi))) {
                        browser.operations_panel().pointer(
                            click(static_cast<float>(xi) + 6.0F, static_cast<float>(yi)), now);
                        clicked = true;
                    }
                }
            }
            REQUIRE(clicked);
            CHECK(browser.operations_panel().snapshot().recent.empty());
            CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
            browser.retry_operation(saved_id);
            CHECK(browser.transfers_pending() == 0);
            CHECK_FALSE(fs::exists(to / "a.txt"));
        }
    }

    // Part 2: Destroy Browser immediately after starting retry preparation on pool_.
    {
        auto browser = std::make_unique<Browser>(
            loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {});
        browser->set_home_trash(dir.path / "Trash");
        browser->open(from);
        browser->set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
            browser->details().folder()->select_name("a.txt");
            browser->take_selection(true);
            browser->open(to);
            REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
            browser->paste();
            REQUIRE(run_until(loop, [&] { return !browser->loading(); }));
        }
        const std::uint64_t retry_id = browser->operations_panel().snapshot().recent.at(0).retry_id;
        REQUIRE(retry_id != 0);

        browser->retry_operation(retry_id);
        browser.reset();  // close window while pool_ prepares retry_requests()
    }
    // Drain posted loop callbacks to confirm none touch the destroyed Browser.
    const auto done = loop.add_timer(50ms, 0ms, [&loop] { loop.quit(0); });
    loop.run();
    loop.remove(done);
    CHECK(fs::exists(from / "a.txt"));
    CHECK_FALSE(fs::exists(to / "a.txt"));
}

TEST_CASE("browser: stopping a multi-folder retry stops the rest and hides Retry") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    for (const char* sub : {"d0", "d1", "d2"}) {
        fs::create_directories(from / sub);
        fs::create_directories(to / sub);
        std::ofstream{from / sub / "bad.txt"} << sub;
    }

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& path, const std::string&, unsigned) {
            return path.ends_with("bad.txt") ? EIO : 0;
        };
        browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now());
        browser.take_selection(true);
        browser.open(to);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.paste();
        while (
            run_until(loop,
                      [&] { return browser.conflict_dialog().is_open() || !browser.loading(); }) &&
            browser.conflict_dialog().is_open()) {
            browser.key(key(XKB_KEY_r), Browser::Clock::now());
        }
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }

    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    const std::uint64_t retry_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_count == 3);

    // Pause the second part (d1) on a conflict after d0 finishes, then cancel the series.
    std::ofstream{to / "d1" / "bad.txt"} << "keep";
    browser.retry_operation(retry_id);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    CHECK(read_text(to / "d0" / "bad.txt") == "d0");
    CHECK_FALSE(fs::exists(to / "d2" / "bad.txt"));

    browser.cancel_transfer();
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    CHECK(read_text(to / "d0" / "bad.txt") == "d0");
    CHECK(read_text(to / "d1" / "bad.txt") == "keep");
    CHECK(fs::exists(from / "d1" / "bad.txt"));
    CHECK(fs::exists(from / "d2" / "bad.txt"));
    CHECK_FALSE(fs::exists(to / "d2" / "bad.txt"));
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 2);
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Cancelled");
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
}

TEST_CASE("browser: New Folder with Selection with a failed item offers no Retry") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    fs::create_directories(from);
    std::ofstream{from / "a.txt"} << "alpha";
    std::ofstream{from / "b.txt"} << "beta";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& path, const std::string&, unsigned) {
            return path.ends_with("b.txt") ? EIO : 0;
        };
        browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now());
        browser.new_folder_with_selection();
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }

    CHECK(read_text(from / "New Folder" / "a.txt") == "alpha");
    CHECK(fs::exists(from / "b.txt"));
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    const FinishedOperation entry = browser.operations_panel().snapshot().recent.at(0);
    CHECK(entry.error);
    CHECK(entry.retry_id == 0);
    CHECK(entry.retry_count == 0);
    CHECK_FALSE(has_palette_command(browser, "command:retry_failed"));
}

TEST_CASE("browser: retrying a cut from another program clears its clipboard") {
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
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");

    int cleared = 0;
    const std::string offer = std::format("cut\nfile://{}", (from / "a.txt").string());
    browser.set_system_clipboard(
        {.offer = [](const auto& /*formats*/) {},
         .clear = [&] { ++cleared; },
         .owned = [] { return false; },
         .generation = [] { return std::uint64_t{7}; },
         .types = [] { return std::vector<std::string>{"x-special/gnome-copied-files"}; },
         .read = [&loop, offer](const std::string& /*type*/,
                                const auto& done) { loop.post([done, offer] { done(offer); }); }});

    browser.open(to);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
        browser.paste();
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }
    CHECK(cleared == 0);
    CHECK(fs::exists(from / "a.txt"));
    CHECK_FALSE(fs::exists(to / "a.txt"));
    const std::uint64_t retry_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);

    browser.retry_operation(retry_id);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(read_text(to / "a.txt") == "alpha");
    CHECK_FALSE(fs::exists(from / "a.txt"));
    CHECK(cleared == 1);
}

TEST_CASE("browser: retry for-the-rest answer does not carry over to a queued copy") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    std::ofstream{from / "a.txt"} << "new-a";
    std::ofstream{from / "b.txt"} << "new-b";
    std::ofstream{to / "b.txt"} << "old-b";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string&, const std::string&, unsigned) { return EIO; };
        browser.details().folder()->select_name("a.txt");
        browser.take_selection(true);
        browser.open(to);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.paste();
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }

    const std::uint64_t retry_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);

    std::ofstream{to / "a.txt"} << "old-a";
    browser.retry_operation(retry_id);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    CHECK(browser.conflict_dialog().conflict().name == "a.txt");

    // Queue another copy with its own conflict while the retry waits for an answer.
    browser.open(from);
    REQUIRE(run_until(loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == from &&
               !browser.details().folder()->model().loading();
    }));
    browser.details().folder()->select_name("b.txt");
    browser.take_selection(false);
    browser.open(to);
    REQUIRE(run_until(loop, [&] {
        return browser.details().folder() && browser.details().folder()->path() == to &&
               !browser.details().folder()->model().loading();
    }));
    browser.paste();
    REQUIRE(browser.operations_panel().snapshot().queued.size() == 1);
    REQUIRE(browser.conflict_dialog().is_open());

    browser.key(key(XKB_KEY_a), Browser::Clock::now());
    browser.key(key(XKB_KEY_r), Browser::Clock::now());
    REQUIRE(
        run_until(loop, [&] { return browser.conflict_dialog().is_open() || !browser.loading(); }));
    REQUIRE(browser.conflict_dialog().is_open());
    CHECK(browser.conflict_dialog().conflict().name == "b.txt");
    CHECK(read_text(to / "a.txt") == "new-a");
    CHECK(read_text(to / "b.txt") == "old-b");

    browser.key(key(XKB_KEY_Escape), Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK(read_text(to / "b.txt") == "old-b");
}

TEST_CASE("browser: retry for-the-rest answer applies to later folders in the same series") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    for (const char* sub : {"d0", "d1"}) {
        fs::create_directories(from / sub);
        fs::create_directories(to / sub);
        std::ofstream{from / sub / "bad.txt"} << std::string{"new-"} + sub;
    }

    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{
        loop, pool, watcher, MimeDatabase::load(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.open(from);
    browser.set_mode(Browser::Mode::details);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& path, const std::string&, unsigned) {
            return path.ends_with("bad.txt") ? EIO : 0;
        };
        browser.key(key(XKB_KEY_a, {.ctrl = true}), Browser::Clock::now());
        browser.take_selection(true);
        browser.open(to);
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
        browser.paste();
        while (
            run_until(loop,
                      [&] { return browser.conflict_dialog().is_open() || !browser.loading(); }) &&
            browser.conflict_dialog().is_open()) {
            browser.key(key(XKB_KEY_r), Browser::Clock::now());
        }
        REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    }

    REQUIRE(browser.operations_panel().snapshot().recent.size() == 1);
    const std::uint64_t retry_id = browser.operations_panel().snapshot().recent.at(0).retry_id;
    REQUIRE(retry_id != 0);
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_count == 2);

    std::ofstream{to / "d0" / "bad.txt"} << "old-d0";
    std::ofstream{to / "d1" / "bad.txt"} << "old-d1";

    browser.retry_operation(retry_id);
    REQUIRE(run_until(loop, [&] { return browser.conflict_dialog().is_open(); }));
    browser.key(key(XKB_KEY_a), Browser::Clock::now());
    browser.key(key(XKB_KEY_r), Browser::Clock::now());

    REQUIRE(
        run_until(loop, [&] { return browser.conflict_dialog().is_open() || !browser.loading(); }));
    CHECK_FALSE(browser.conflict_dialog().is_open());
    REQUIRE_FALSE(browser.loading());
    CHECK(read_text(to / "d0" / "bad.txt") == "new-d0");
    CHECK(read_text(to / "d1" / "bad.txt") == "new-d1");
    CHECK_FALSE(fs::exists(from / "d0" / "bad.txt"));
    CHECK_FALSE(fs::exists(from / "d1" / "bad.txt"));
    REQUIRE(browser.operations_panel().snapshot().recent.size() == 2);
    CHECK(browser.operations_panel().snapshot().recent.at(0).status == "Done");
    CHECK(browser.operations_panel().snapshot().recent.at(0).retry_id == 0);
}
