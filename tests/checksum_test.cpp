#include "nordend/fs/checksum.hpp"

#include <GLES3/gl3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <utility>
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
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::Checksum;
using nordend::fs::ChecksumProblem;
using nordend::fs::Sha256;
using nordend::test::TempDir;
using nordend::ui::PointerEvent;
using nordend::views::Browser;
using nordend::views::InfoPane;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kAbc =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

std::span<const std::uint8_t> bytes_of(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};  // NOLINT
}

std::string hex(const Sha256& sum) {
    std::string out;
    for (const std::uint8_t byte : sum.digest()) {
        out += std::format("{:02x}", byte);
    }
    return out;
}

std::string sum_of(std::string_view text) {
    Sha256 sum;
    sum.update(bytes_of(text));
    return hex(sum);
}

Checksum sum_file(const fs::path& file) {
    std::atomic<std::uint64_t> read{0};
    return nordend::fs::sha256_of(file, CancelToken{}, read);
}

// A file of zeros that takes no room.
fs::path sparse(const fs::path& file, std::uint64_t size) {
    std::ofstream{file}.close();
    fs::resize_file(file, size);
    return file;
}

// Sums file on a thread and calls meanwhile() once the first bytes are read.
Checksum sum_while(
    const fs::path& file,
    const std::function<void(CancelToken&, const std::atomic<std::uint64_t>&)>& meanwhile) {
    std::atomic<std::uint64_t> read{0};
    CancelToken token;
    Checksum result;
    std::jthread reader{[&] { result = nordend::fs::sha256_of(file, token, read); }};
    while (read.load() == 0) {
        std::this_thread::yield();
    }
    meanwhile(token, read);
    reader.join();
    return result;
}

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(20s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

constexpr std::int32_t kWidth = 1000;
constexpr std::int32_t kHeight = 700;

std::unique_ptr<nordend::ui::Offscreen> offscreen() {
    try {
        return std::make_unique<nordend::ui::Offscreen>(kWidth, kHeight);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

// The details view on a folder with abc.txt ("abc") and big (sparse, never summed to its end).
struct Window {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    std::string copied;
    std::unique_ptr<Browser> browser;

    Window() {
        fs::create_directories(root);
        std::ofstream{root / "abc.txt"} << "abc";
        sparse(root / "big", std::uint64_t{1} << 40U);
        browser = std::make_unique<Browser>(
            loop, pool, watcher, nordend::fs::MimeDatabase::load(), [] {},
            [](nordend::ui::CursorShape /*shape*/) {});
        nordend::views::SystemClipboard clipboard;
        clipboard.offer = [this](const auto& formats) { copied = formats.front().second; };
        browser->set_system_clipboard(std::move(clipboard));
        browser->open(root);
        browser->set_mode(Browser::Mode::details);
        REQUIRE(run_until(loop, [this] { return !browser->loading(); }));
    }

    InfoPane& pane() { return browser->info_pane(); }

    void draw(float width = kWidth) {
        renderer.begin_frame(kWidth, kHeight, 1.0F, {});
        browser->draw(renderer, {0.0F, 0.0F, width, kHeight}, nordend::theme::Palette{}, icons,
                      Browser::Clock::now());
        renderer.end_frame();
    }

    void choose(const std::string& name) {
        browser->details().folder()->select_name(name);
        draw();
    }

    void click(const nordend::ui::Rect& rect) {
        REQUIRE(rect.width > 0.0F);
        for (const auto kind : {PointerEvent::Kind::press, PointerEvent::Kind::release}) {
            browser->pointer({.kind = kind,
                              .x = rect.x + (rect.width / 2.0F),
                              .y = rect.y + (rect.height / 2.0F),
                              .button = nordend::ui::PointerButton::left,
                              .click_count = 1},
                             Browser::Clock::now());
        }
        draw();
    }

    void press(xkb_keysym_t keysym) {
        nordend::ui::KeyEvent event;
        event.keysym = keysym;
        event.modifiers = {.ctrl = true};
        browser->key(event, Browser::Clock::now());
        draw();
    }

    bool summed() {
        const bool ok = run_until(loop, [this] { return pane().sum() != nullptr; });
        draw();
        return ok;
    }
};

}  // namespace

TEST_CASE("sha256: the FIPS 180-4 examples of NIST, whole and in pieces") {
    CHECK(sum_of("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hex(Sha256{}) == sum_of(""));
    CHECK(sum_of("abc") == kAbc);
    CHECK(sum_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(sum_of("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                 "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    const std::string million(1'000'000, 'a');
    constexpr std::string_view kMillion =
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
    CHECK(sum_of(million) == kMillion);
    // Around the 64-byte block, and pieces that do not line up with it.
    for (const std::size_t piece : {1UL, 63UL, 64UL, 65UL, 4099UL}) {
        Sha256 sum;
        for (std::size_t at = 0; at < million.size(); at += piece) {
            sum.update(bytes_of(std::string_view{million}.substr(at, piece)));
        }
        CHECK(hex(sum) == kMillion);
    }
}

TEST_CASE("sha256: a file, an empty one, through a link; not a folder, a pipe or nothing") {
    const TempDir dir;
    const fs::path abc = dir.write("abc", "abc");
    CHECK(sum_file(abc).sha256 == kAbc);
    CHECK(sum_file(dir.write("empty", "")).sha256 == sum_of(""));
    fs::create_symlink("abc", dir.path / "link");
    CHECK(sum_file(dir.path / "link").sha256 == kAbc);

    CHECK(sum_file(dir.path).problem != ChecksumProblem::none);
    REQUIRE(::mkfifo((dir.path / "pipe").c_str(), 0600) == 0);
    CHECK(sum_file(dir.path / "pipe").problem == ChecksumProblem::changed);  // and returns
    const Checksum missing = sum_file(dir.path / "missing");
    CHECK(missing.problem == ChecksumProblem::unreadable);
    CHECK(missing.error == std::errc::no_such_file_or_directory);
    CHECK(missing.sha256.empty());
}

TEST_CASE("sha256: a file written to, replaced or cut while it is read gives no sum") {
    const TempDir dir;
    constexpr std::uint64_t size = std::uint64_t{16} << 20U;
    const fs::path file = dir.path / "big";
    const auto problem = [&](const std::function<void()>& change) {
        for (int attempt = 0; attempt < 50; ++attempt) {
            sparse(file, size);
            std::this_thread::sleep_for(20ms);  // past the clock tick of its times
            bool in_time = false;
            const Checksum result = sum_while(file, [&](CancelToken&, const auto& read) {
                change();
                in_time = read.load() < size;
            });
            if (in_time) {
                return result.problem;
            }
        }
        return ChecksumProblem::cancelled;  // never while it was read
    };
    CHECK(problem([] {}) == ChecksumProblem::none);
    CHECK(problem([&] { std::fstream{file, std::ios::in | std::ios::out} << "x"; }) ==
          ChecksumProblem::changed);
    CHECK(problem([&] { fs::resize_file(file, size * 2); }) == ChecksumProblem::changed);
    CHECK(problem([&] { fs::resize_file(file, size / 2); }) == ChecksumProblem::changed);
    CHECK(problem([&] {
              const fs::path other = sparse(dir.path / "other", size);
              fs::rename(other, file);
          }) == ChecksumProblem::changed);
    CHECK(problem([&] { fs::remove(file); }) == ChecksumProblem::changed);
}

TEST_CASE("sha256: cancelling stops the read") {
    const TempDir dir;
    const fs::path file = sparse(dir.path / "big", std::uint64_t{1} << 40U);  // hours of reading
    const Checksum result =
        sum_while(file, [](CancelToken& token, const auto& /*read*/) { token.cancel(); });
    CHECK(result.problem == ChecksumProblem::cancelled);
    CHECK(result.sha256.empty());
}

TEST_CASE("info pane: the SHA-256 is added up only when asked for, then selected and copied") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    Window w;
    w.choose("abc.txt");
    REQUIRE(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.draw();
    CHECK(w.pane().sum() == nullptr);  // nothing by itself
    CHECK(w.pane().sum_text_rect().width == 0.0F);

    w.click(w.pane().sum_link_rect());  // Calculate
    REQUIRE(w.summed());
    CHECK(w.pane().sum()->sha256 == kAbc);

    w.click(w.pane().sum_link_rect());  // Copy
    CHECK(w.copied == kAbc);

    // A click on the digits selects them for Ctrl+C; without that Ctrl+C takes the file.
    w.copied.clear();
    w.press(XKB_KEY_c);
    CHECK(w.copied != kAbc);
    w.click(w.pane().sum_text_rect());
    CHECK(w.pane().selected_sum() == kAbc);
    w.press(XKB_KEY_c);
    CHECK(w.copied == kAbc);
    w.click({300.0F, 600.0F, 10.0F, 10.0F});  // elsewhere
    CHECK(w.pane().selected_sum().empty());
}

TEST_CASE("info pane: a sum goes when its file changes or another is selected") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    Window w;
    w.choose("abc.txt");
    w.click(w.pane().sum_link_rect());
    REQUIRE(w.summed());
    std::ofstream{w.root / "abc.txt"} << "abcd";
    CHECK(run_until(w.loop, [&w] {
        w.draw();
        return w.pane().sum() == nullptr;
    }));

    w.click(w.pane().sum_link_rect());
    REQUIRE(w.summed());
    CHECK(w.pane().sum()->sha256 == sum_of("abcd"));
    w.choose("big");
    CHECK(w.pane().sum() == nullptr);
}

TEST_CASE("info pane: a sum under way stops with Cancel, another file, the pane or its disk") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    Window w;
    w.choose("big");
    REQUIRE(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.draw();
    const auto start = [&w] {
        w.click(w.pane().sum_link_rect());
        REQUIRE(w.pane().loading());
    };
    start();
    w.click(w.pane().sum_link_rect());  // Cancel
    CHECK_FALSE(w.pane().loading());

    start();
    w.pane().forget_sum_in(w.dir.path / "elsewhere");
    CHECK(w.pane().loading());
    w.pane().forget_sum_in(w.dir.path);
    CHECK_FALSE(w.pane().loading());
    w.draw();

    start();
    w.press(XKB_KEY_i);  // Ctrl+I hides the pane
    CHECK_FALSE(w.pane().loading());
    w.press(XKB_KEY_i);

    start();
    w.choose("abc.txt");
    CHECK(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.choose("big");
    CHECK(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.draw();

    // Written to while it is read: said, not summed.
    start();
    REQUIRE(run_until(w.loop, [&w] { return w.pane().sum_reading(); }));
    fs::resize_file(w.root / "big", 5);
    CHECK(run_until(w.loop, [&w] {
        w.draw();
        return w.pane().sum() != nullptr;
    }));
    CHECK(w.pane().sum()->problem == ChecksumProblem::changed);
    w.click(w.pane().sum_link_rect());  // Try Again
    REQUIRE(w.summed());
    CHECK(w.pane().sum()->sha256 == sum_of(std::string(5, '\0')));

    // The window closes at once.
    sparse(w.root / "big", std::uint64_t{1} << 40U);
    CHECK(run_until(w.loop, [&w] {
        w.draw();
        return w.pane().sum() == nullptr;
    }));
    start();
    const auto before = std::chrono::steady_clock::now();
    w.browser.reset();
    CHECK(std::chrono::steady_clock::now() - before < 2s);
}

TEST_CASE("info pane: Ctrl+K offers the SHA-256 only where the pane has room") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    Window w;
    w.browser->set_sidebar_visible(false);
    w.choose("abc.txt");
    const auto calculate = [&w](float width) {
        w.draw(width);
        for (const nordend::views::PaletteItem& item : w.browser->palette_items()) {
            if (item.id == "command:sha256") {
                item.action();
                w.draw(width);
                return true;
            }
        }
        return false;
    };
    w.browser->set_info_visible(false);
    CHECK_FALSE(calculate(540.0F));
    CHECK_FALSE(w.browser->info_visible());
    CHECK(calculate(1000.0F));
    CHECK(w.browser->info_visible());
    REQUIRE(w.summed());
    CHECK(w.pane().sum()->sha256 == kAbc);

    w.browser->toggle_split();
    REQUIRE(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.browser->details().folder()->select_name("abc.txt");
    CHECK_FALSE(calculate(670.0F));
    CHECK(calculate(690.0F));

    // The columns show it anyway: the other views keep their pane hidden.
    w.browser->toggle_split();
    w.browser->set_info_visible(false);
    w.browser->set_mode(Browser::Mode::columns);
    REQUIRE(run_until(w.loop, [&w] { return !w.browser->loading(); }));
    w.browser->columns().focused_folder()->select_name("abc.txt");
    CHECK(calculate(540.0F));
    CHECK_FALSE(w.browser->info_visible());
}
