#include "nordend/core/memory.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/folder.hpp"
#include "temp_dir.hpp"

namespace {

// The "Swap:" line of /proc/self/smaps_rollup, for the message when a check fails: memory swapped
// out is not counted as the process's anonymous memory.
std::string swap_line() {
    std::ifstream in{"/proc/self/smaps_rollup"};
    std::string line;
    while (std::getline(in, line)) {
        if (line.starts_with("Swap:")) {
            return line;
        }
    }
    return "Swap: ?";
}

}  // namespace

TEST_CASE("memory report: the process, malloc and the lines for the log") {
    const nordend::core::MemoryReport before = nordend::core::read_memory_report();
    CHECK(before.rss > 0);
    CHECK(before.anonymous > 0);
    CHECK(before.anonymous <= before.rss);
    REQUIRE_FALSE(before.mappings.empty());
    for (std::size_t i = 1; i < before.mappings.size(); ++i) {
        CHECK(before.mappings[i - 1].rss >= before.mappings[i].rss);  // largest first
    }

    // 64 MB from malloc: malloc counts it. Whether the process grows by it depends on what malloc
    // kept from earlier tests (once on Fedora it reused resident pages: the process's anonymous
    // memory came out the same to the byte, *to be verified*), so the process is checked below
    // with a mapping of its own.
    constexpr std::size_t size = std::size_t{64} << 20U;
    std::vector<std::uint8_t> block(size, 1);
    asm volatile("" : : "r"(block.data()) : "memory");  // NOLINT(hicpp-no-assembler)
    const nordend::core::MemoryReport during = nordend::core::read_memory_report();
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    // glibc's counters (mallinfo2): musl has none, and under a sanitizer malloc is its own.
    CHECK(during.heap_in_use >= before.heap_in_use + size);
#endif

    // 64 MB mapped and touched here: new pages, which the process's anonymous memory must show.
    const nordend::core::MemoryReport unmapped = nordend::core::read_memory_report();
    void* const mapped =
        ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(mapped != MAP_FAILED);  // NOLINT(performance-no-int-to-ptr)
    std::memset(mapped, 1, size);
    asm volatile("" : : "r"(mapped) : "memory");  // NOLINT(hicpp-no-assembler)
    const nordend::core::MemoryReport touched = nordend::core::read_memory_report();
    ::munmap(mapped, size);
    INFO("anonymous " << unmapped.anonymous << " before the mapping, " << touched.anonymous
                      << " with it; malloc's arena " << during.heap_arena << ", mmapped "
                      << during.heap_mmapped << "; " << swap_line());
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    // Other threads (earlier tests' pools, malloc's arenas) may give pages back between the two
    // reads (124 KB short of the block once in the CI): a margin.
    constexpr std::size_t margin = std::size_t{4} << 20U;
    CHECK(touched.anonymous + margin >= unmapped.anonymous + size);
#else
    // The sanitizer's allocator gives freed memory back on its own, between the two reads too
    // (135 MB once in the CI, more than the block): no difference holds, only that the process
    // holds the mapping.
    CHECK(touched.anonymous >= size);
#endif

    const std::vector<std::string> lines = nordend::core::describe(during);
    REQUIRE(lines.size() >= 3);
    CHECK(lines[0].starts_with("process: rss "));
    CHECK(lines.at(1).starts_with("malloc: "));
    CHECK(lines[2].starts_with("gpu: "));  // "?" without a GPU client in the tests
    CHECK(block.back() == 1);
}

TEST_CASE("memory: large blocks go back to the system once freed") {
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    nordend::core::give_back_large_blocks();
    const nordend::core::MemoryReport before = nordend::core::read_memory_report();
    for (int i = 0; i < 8; ++i) {
        // 20 MB, as a decoded photo preview: over the threshold, so a mapping of its own.
        std::vector<std::uint8_t> block(std::size_t{20} << 20U, static_cast<std::uint8_t>(i));
        CHECK(block.back() == i);
    }
    const nordend::core::MemoryReport after = nordend::core::read_memory_report();
    // malloc's own counters, not the process's anonymous memory: another thread still running
    // from an earlier test (Mesa's software renderer keeps some) may allocate meanwhile.
    CHECK(after.heap_free < before.heap_free + (std::size_t{4} << 20U));    // nothing kept free
    CHECK(after.heap_mmapped <= before.heap_mmapped);                       // each unmapped
    CHECK(after.heap_arena < before.heap_arena + (std::size_t{4} << 20U));  // none in the heap
#endif
}

TEST_CASE("idle trim: coalesces a burst into one call and defers while active") {
    using namespace std::chrono_literals;
    using nordend::core::EventLoop;
    using nordend::core::IdleTrim;

    const auto run_for = [](EventLoop& loop, std::chrono::milliseconds time) {
        const auto stop = loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
        loop.run();
        loop.remove(stop);
    };
    const auto run_until = [](EventLoop& loop, const std::function<bool()>& done) {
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
    };

    CHECK(IdleTrim::kDefaultDelay == 2s);

    EventLoop loop;
    const IdleTrim::TimePoint t0 = IdleTrim::Clock::now();
    IdleTrim::TimePoint fake_now = t0;
    int runs = 0;

    SUBCASE("a burst of requests fires once after the quiet window") {
        IdleTrim trim{loop, 15ms, [&] { ++runs; }, [&] { return fake_now; }};
        trim.request(t0);
        trim.request(t0 + 2ms);
        trim.request(t0 + 5ms);
        CHECK(trim.pending());
        CHECK(runs == 0);

        // Before last_activity + delay (t0 + 20ms) on the injected clock, the timer re-arms
        // without calling the trim action.
        fake_now = t0 + 10ms;
        run_for(loop, 30ms);
        CHECK(runs == 0);
        CHECK(trim.pending());

        // Once the quiet window has elapsed, it fires once and disarms.
        fake_now = t0 + 25ms;
        REQUIRE(run_until(loop, [&] { return runs == 1; }));
        CHECK_FALSE(trim.pending());
        run_for(loop, 30ms);
        CHECK(runs == 1);

        // A later request arms again and fires once more.
        trim.request(fake_now);
        CHECK(trim.pending());
        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return runs == 2; }));
        CHECK_FALSE(trim.pending());
    }

    SUBCASE("activity during the window postpones trim until quiet") {
        IdleTrim trim{loop, 15ms, [&] { ++runs; }, [&] { return fake_now; }};
        trim.request(t0);
        int ticks = 0;
        EventLoop::SourceId activity = 0;
        activity = loop.add_timer(5ms, 5ms, [&] {
            fake_now += 5ms;
            trim.note_activity(fake_now);
            CHECK(runs == 0);
            CHECK(trim.pending());
            if (++ticks == 5) {
                loop.remove(activity);
                loop.quit(0);
            }
        });
        const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
        loop.run();
        loop.remove(watchdog);
        CHECK(ticks == 5);
        CHECK(runs == 0);
        CHECK(trim.pending());

        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return runs == 1; }));
        CHECK_FALSE(trim.pending());
    }

    SUBCASE("activity without a request never arms, and destruction cancels a pending timer") {
        {
            IdleTrim trim{loop, 15ms, [&] { ++runs; }, [&] { return fake_now; }};
            trim.note_activity(t0);
            CHECK_FALSE(trim.pending());
            fake_now = t0 + 30ms;
            run_for(loop, 25ms);
            CHECK(runs == 0);

            trim.request(fake_now);
            CHECK(trim.pending());
            fake_now += 30ms;
        }
        // Destroyed before the timer fired: the removed timer never runs.
        run_for(loop, 30ms);
        CHECK(runs == 0);
    }

    SUBCASE("empty action is a no-op") {
        IdleTrim trim{loop, 15ms, {}, [&] { return fake_now; }};
        trim.request(t0);
        CHECK_FALSE(trim.pending());
        trim.note_activity(t0 + 5ms);
        CHECK_FALSE(trim.pending());
    }

    SUBCASE("timer creation failure skips trim without throwing") {
        IdleTrim trim{loop, 15ms, [&] { ++runs; }, [&] { return fake_now; }};
        int arm_attempts = 0;
        trim.set_arm_override(
            [&](std::chrono::milliseconds /*wait*/,
                const std::function<void()>& /*callback*/) -> EventLoop::SourceId {
                ++arm_attempts;
                throw std::runtime_error{"timerfd_create: Too many open files"};
            });
        trim.request(t0);
        CHECK(arm_attempts == 1);
        CHECK_FALSE(trim.pending());
        CHECK(runs == 0);

        // Failure while re-arming during activity also clears pending without throwing.
        bool fail_next = false;
        trim.set_arm_override([&](std::chrono::milliseconds wait,
                                  std::function<void()> callback) -> EventLoop::SourceId {
            ++arm_attempts;
            if (fail_next) {
                throw std::runtime_error{"timerfd_create: Too many open files"};
            }
            return loop.add_timer(wait, 0ms, std::move(callback));
        });
        trim.request(t0);
        CHECK(trim.pending());
        fail_next = true;
        fake_now = t0 + 5ms;
        trim.note_activity(fake_now);
        REQUIRE(run_until(loop, [&] { return !trim.pending(); }));
        CHECK(arm_attempts == 3);
        CHECK(runs == 0);

        // Once arming succeeds again, a later request runs normally.
        trim.set_arm_override({});
        trim.request(fake_now);
        CHECK(trim.pending());
        fake_now += 20ms;
        REQUIRE(run_until(loop, [&] { return runs == 1; }));
        CHECK_FALSE(trim.pending());
    }
}

TEST_CASE("idle trim: browser schedules trim on quick look close, tab close and folder release") {
    using namespace std::chrono_literals;
    using nordend::core::EventLoop;
    using nordend::core::WorkerPool;
    using nordend::views::Browser;

    const auto run_until = [](EventLoop& loop, const std::function<bool()>& done) {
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
    };

    const nordend::test::TempDir dir;
    const std::filesystem::path small_a = dir.path / "a";
    const std::filesystem::path small_b = dir.path / "b";
    std::filesystem::create_directory(small_a);
    std::filesystem::create_directory(small_b);
    std::ofstream{small_a / "one.txt"} << "one";
    std::ofstream{small_a / "two.txt"} << "two";
    std::ofstream{small_a / ".hidden"} << "dot";
    std::ofstream{small_b / "other.txt"} << "other";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();

    // Folder reports total entries (shown + hidden) on destruction.
    std::size_t released_entries = 0;
    {
        auto folder = std::make_shared<nordend::views::Folder>(
            loop, pool, watcher, mime, small_a, [] {}, false);
        folder->set_destroy_handler([&](std::size_t count) { released_entries = count; });
        REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
        CHECK(folder->entries().size() == 2);
        CHECK(folder->hidden_count() == 1);
    }
    CHECK(released_entries == 3);

    // A throwing destroy handler never escapes ~Folder().
    bool destroy_called = false;
    {
        auto folder = std::make_shared<nordend::views::Folder>(
            loop, pool, watcher, mime, small_a, [] {}, false);
        folder->set_destroy_handler([&](std::size_t /*count*/) {
            destroy_called = true;
            throw std::runtime_error{"boom"};
        });
        REQUIRE(run_until(loop, [&] { return !folder->model().loading(); }));
    }
    CHECK(destroy_called);

    // Leaving a small folder does not schedule a trim.
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    browser.open(small_a);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.open(small_b);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    CHECK_FALSE(browser.idle_trim_pending());

    // Loading a large one does: its list outgrew several buffers (glibc only).
    const std::filesystem::path large = dir.path / "large";
    std::filesystem::create_directory(large);
    for (std::size_t i = 0; i < Browser::kLargeFolderTrimThreshold; ++i) {
        std::ofstream{large / std::to_string(i)};
    }
    {
        Browser large_browser{loop, pool,  watcher,
                              mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
        large_browser.open(large);
        REQUIRE(run_until(loop, [&] { return !large_browser.loading(); }));
#ifdef __GLIBC__
        CHECK(large_browser.idle_trim_pending());
#else
        CHECK_FALSE(large_browser.idle_trim_pending());
#endif
    }

    // Closing an open Quick Look schedules a trim (glibc only).
    nordend::ui::KeyEvent key;
    key.keysym = XKB_KEY_Down;
    browser.key(key, Browser::Clock::now());
    key.keysym = XKB_KEY_space;
    browser.key(key, Browser::Clock::now());
    REQUIRE(browser.quick_look().is_open());
    CHECK_FALSE(browser.idle_trim_pending());
    key.keysym = XKB_KEY_Escape;
    browser.key(key, Browser::Clock::now());
    CHECK_FALSE(browser.quick_look().is_open());
#ifdef __GLIBC__
    CHECK(browser.idle_trim_pending());
#else
    CHECK_FALSE(browser.idle_trim_pending());
#endif

    // Closing a tab schedules a trim (glibc only).
    Browser tab_browser{loop, pool,  watcher,
                        mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    tab_browser.open(small_a);
    REQUIRE(run_until(loop, [&] { return !tab_browser.loading(); }));
    tab_browser.new_tab();
    REQUIRE(run_until(loop, [&] { return !tab_browser.loading(); }));
    CHECK_FALSE(tab_browser.idle_trim_pending());
    tab_browser.close_tab(1);
#ifdef __GLIBC__
    CHECK(tab_browser.idle_trim_pending());
#else
    CHECK_FALSE(tab_browser.idle_trim_pending());
#endif

    // Closing a split pane schedules a trim (glibc only).
    Browser split_browser{loop, pool,  watcher,
                          mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    split_browser.open(small_a);
    REQUIRE(run_until(loop, [&] { return !split_browser.loading(); }));
    split_browser.toggle_split();
    REQUIRE(split_browser.is_split());
    REQUIRE(run_until(loop, [&] { return !split_browser.loading(); }));
    CHECK_FALSE(split_browser.idle_trim_pending());
    split_browser.close_split();
    CHECK_FALSE(split_browser.is_split());
#ifdef __GLIBC__
    CHECK(split_browser.idle_trim_pending());
#else
    CHECK_FALSE(split_browser.idle_trim_pending());
#endif
}
