#include "nordend/fs/disk_usage.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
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
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/disk_usage_layout.hpp"
#include "nordend/views/disk_usage_panel.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DiskUsageBlocks;
using nordend::fs::DiskUsagePhase;
using nordend::fs::DiskUsageSnapshot;
using nordend::fs::DiskUsageTree;
using nordend::fs::walk_disk_usage;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::compute_sunburst_layout;
using nordend::views::compute_treemap_layout;
using nordend::views::DiskUsagePanel;
using nordend::views::hit_test_sunburst;
using nordend::views::hit_test_treemap;
using nordend::views::SunburstHit;
using nordend::views::SunburstLayout;
using nordend::views::TreemapRect;
using namespace std::chrono_literals;
namespace stdfs = std::filesystem;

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

}  // namespace

TEST_CASE("disk usage: DiskUsageBlocks grows across block boundaries without moving items") {
    DiskUsageBlocks<std::uint32_t> blocks;
    constexpr std::size_t kCount = 5000;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        blocks.store(i, i * 3U + 1U);
    }
    blocks.set_size(kCount);
    REQUIRE(blocks.size() == kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        CHECK(blocks[i] == i * 3U + 1U);
    }
}

TEST_CASE(
    "disk usage: walk measures allocated space, sorts largest first, deduplicates hardlinks") {
    const TempDir dir;
    stdfs::create_directories(dir.path / "alpha");
    stdfs::create_directories(dir.path / "beta");
    // Separate files keep alpha larger even if compression or delayed allocation shrinks each
    // file to one 512 B block while beta's single file already has its 4 KiB on disk.
    const std::string block(4 * 1024, 'A');
    std::ofstream{dir.path / "alpha/big.bin"} << std::string(64 * 1024, 'A');
    constexpr std::uint64_t kExtraFiles = 64;
    for (std::uint64_t i = 0; i < kExtraFiles; ++i) {
        std::ofstream{dir.path / "alpha" / ("part_" + std::to_string(i) + ".bin")} << block;
    }
    std::ofstream{dir.path / "beta/small.bin"} << std::string(4 * 1024, 'B');
    // Hard link: bytes must belong deterministically to "alpha/big.bin" (< "beta/link.bin").
    stdfs::create_hard_link(dir.path / "alpha/big.bin", dir.path / "beta/link.bin");

    const DiskUsageSnapshot snap = walk_disk_usage(dir.path, CancelToken{});
    REQUIRE(snap.phase == DiskUsagePhase::complete);
    REQUIRE(snap.tree != nullptr);
    CHECK(snap.files == kExtraFiles + 3);
    CHECK(snap.folders == 2);
    const DiskUsageTree& tree = *snap.tree;
    const auto root_children = tree.children_of(0);
    REQUIRE(root_children.size() == 2);
    // alpha holds big.bin and the extra files; beta holds only small.bin (link.bin has 0).
    CHECK(tree.nodes[root_children[0]].name() == "alpha");
    CHECK(tree.nodes[root_children[1]].name() == "beta");
    CHECK(tree.nodes[root_children[0]].bytes > tree.nodes[root_children[1]].bytes);

    std::uint64_t link_bytes = 999999;
    for (const std::uint32_t child : tree.children_of(root_children[1])) {
        if (tree.nodes[child].name() == "link.bin") {
            link_bytes = tree.nodes[child].bytes;
        }
    }
    CHECK(link_bytes == 0);
    CHECK(tree.path_of(root_children[0]) == dir.path / "alpha");
}

TEST_CASE("disk usage: treemap and sunburst layouts with hit testing") {
    const TempDir dir;
    stdfs::create_directories(dir.path / "photos/2026");
    stdfs::create_directories(dir.path / "docs");
    std::ofstream{dir.path / "photos/2026/a.bin"} << std::string(128 * 1024, 'x');
    std::ofstream{dir.path / "docs/b.bin"} << std::string(32 * 1024, 'y');

    const DiskUsageSnapshot snap = walk_disk_usage(dir.path, CancelToken{});
    REQUIRE(snap.tree != nullptr);

    const std::vector<TreemapRect> rects = compute_treemap_layout(*snap.tree, 0, 600.0F, 400.0F);
    REQUIRE(!rects.empty());
    const TreemapRect& first = rects.front();
    const auto hit = hit_test_treemap(rects, first.x + 2.0F, first.y + 2.0F);
    CHECK(hit.has_value());
    CHECK_FALSE(hit_test_treemap(rects, -5.0F, -5.0F).has_value());

    const SunburstLayout sunburst = compute_sunburst_layout(*snap.tree, 0, 500.0F, 500.0F);
    REQUIRE(!sunburst.sectors.empty());
    const SunburstHit hub = hit_test_sunburst(sunburst, sunburst.center_x, sunburst.center_y);
    CHECK(hub.in_hub);
    CHECK_FALSE(hub.sector_index.has_value());
    CHECK_FALSE(hit_test_sunburst(sunburst, 0.0F, 0.0F).in_hub);
}

TEST_CASE("disk usage: panel opens in browser, switches modes, navigates and renders on GPU") {
    const TempDir dir;
    stdfs::create_directories(dir.path / "big");
    std::ofstream{dir.path / "big/payload.bin"} << std::string(64 * 1024, 'z');
    std::ofstream{dir.path / "note.txt"} << std::string(4 * 1024, 'n');

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));

    browser.open_disk_usage(dir.path);
    REQUIRE(browser.disk_usage_panel().is_open());
    REQUIRE(run_until(loop, [&] { return !browser.disk_usage_panel().scanning(); }));
    REQUIRE(browser.disk_usage_panel().snapshot().phase == DiskUsagePhase::complete);

    // Navigate down into "big" with Down then Enter.
    nordend::ui::KeyEvent down;
    down.keysym = XKB_KEY_Down;
    CHECK(browser.key(down, Browser::Clock::now()));
    CHECK(browser.disk_usage_panel().selected_node().has_value());

    nordend::ui::KeyEvent enter;
    enter.keysym = XKB_KEY_Return;
    CHECK(browser.key(enter, Browser::Clock::now()));
    CHECK(browser.disk_usage_panel().current_node() != 0);

    // Switch to sunburst and render offscreen if OpenGL is available.
    browser.disk_usage_panel().set_chart_mode(DiskUsagePanel::ChartMode::sunburst);
    try {
        nordend::ui::Offscreen gl{960, 640};
        nordend::ui::FontSystem fonts;
        nordend::ui::Renderer renderer{fonts};
        nordend::ui::IconSet icons{fonts};
        renderer.begin_frame(960, 640, 1.0F, {});
        browser.draw(renderer, {0.0F, 0.0F, 960.0F, 640.0F}, nordend::theme::Palette{}, icons,
                     Browser::Clock::now());
        renderer.end_frame();
        browser.disk_usage_panel().set_chart_mode(DiskUsagePanel::ChartMode::treemap);
        renderer.begin_frame(960, 640, 1.0F, {});
        browser.draw(renderer, {0.0F, 0.0F, 960.0F, 640.0F}, nordend::theme::Palette{}, icons,
                     Browser::Clock::now());
        renderer.end_frame();
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
    }

    // Backspace goes back to root, Escape twice clears selection then closes.
    nordend::ui::KeyEvent back;
    back.keysym = XKB_KEY_BackSpace;
    CHECK(browser.key(back, Browser::Clock::now()));
    CHECK(browser.disk_usage_panel().current_node() == 0);

    nordend::ui::KeyEvent esc;
    esc.keysym = XKB_KEY_Escape;
    CHECK(browser.key(esc, Browser::Clock::now()));  // clears selection on "big"
    CHECK(browser.disk_usage_panel().is_open());
    CHECK(browser.key(esc, Browser::Clock::now()));  // closes panel
    CHECK_FALSE(browser.disk_usage_panel().is_open());
}
