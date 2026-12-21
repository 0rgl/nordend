#include <GLES3/gl3.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "egl_robustness.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/color.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/texture.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/quick_look.hpp"
#include "nordend/views/thumbnails.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace ui = nordend::ui;
namespace views = nordend::views;
using namespace std::chrono_literals;

namespace {

constexpr std::int32_t kWidth = 240;
constexpr std::int32_t kHeight = 80;

fs::path image_data() { return fs::path{NORDEND_TEST_DATA} / "image"; }

std::unique_ptr<ui::Offscreen> offscreen(std::int32_t width = kWidth,
                                         std::int32_t height = kHeight) {
    try {
        return std::make_unique<ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

bool run_until(nordend::core::EventLoop& loop, const std::function<bool()>& done) {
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

std::array<std::uint8_t, 4> read_pixel(std::int32_t x, std::int32_t y) {
    std::array<std::uint8_t, 4> rgba{};
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    return rgba;
}

}  // namespace

TEST_CASE("gl robustness: extension matching and reset status helpers") {
    CHECK_FALSE(ui::has_egl_extension(nullptr, "EGL_EXT_create_context_robustness"));
    CHECK_FALSE(ui::has_egl_extension("", "EGL_EXT_create_context_robustness"));
    CHECK(ui::has_egl_extension("EGL_EXT_create_context_robustness",
                                "EGL_EXT_create_context_robustness"));
    CHECK(ui::has_egl_extension("EGL_KHR_image EGL_EXT_create_context_robustness EGL_KHR_fence",
                                "EGL_EXT_create_context_robustness"));
    CHECK_FALSE(ui::has_egl_extension("EGL_EXT_create_context_robustness_extra",
                                      "EGL_EXT_create_context_robustness"));
    CHECK_FALSE(ui::has_egl_extension("MY_EGL_EXT_create_context_robustness",
                                      "EGL_EXT_create_context_robustness"));

    CHECK(std::string_view{ui::reset_status_name(GL_NO_ERROR)} == "none");
    CHECK(std::string_view{ui::reset_status_name(ui::kGuiltyContextReset)} == "guilty");
    CHECK(std::string_view{ui::reset_status_name(ui::kInnocentContextReset)} == "innocent");
    CHECK(std::string_view{ui::reset_status_name(ui::kUnknownContextReset)} == "unknown");
    CHECK(std::string_view{ui::reset_status_name(0x9999U)} == "other");
}

TEST_CASE("gl robustness: reset limiter caps attempts in window and expires old ones") {
    ui::ResetLimiter limiter{3, 10s};
    const ui::ResetLimiter::TimePoint t0 = ui::ResetLimiter::Clock::now();

    CHECK(limiter.allow(t0));
    CHECK(limiter.recent_attempts() == 1);
    CHECK(limiter.allow(t0 + 2s));
    CHECK(limiter.recent_attempts() == 2);
    CHECK(limiter.allow(t0 + 5s));
    CHECK(limiter.recent_attempts() == 3);
    CHECK_FALSE(limiter.allow(t0 + 9s));
    CHECK(limiter.recent_attempts() == 3);

    // After 10 s the first entry expires, opening one slot again.
    CHECK(limiter.allow(t0 + 10s));
    CHECK(limiter.recent_attempts() == 3);
    CHECK_FALSE(limiter.allow(t0 + 11s));

    // After a quiet window all entries expire.
    CHECK(limiter.allow(t0 + 25s));
    CHECK(limiter.recent_attempts() == 1);
}

TEST_CASE("gl robustness: offscreen query and reset injection hook") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen(32, 32);
    if (!gl) {
        return;
    }
    CHECK(gl->graphics_reset_status() == GL_NO_ERROR);

    GLenum injected = ui::kInnocentContextReset;
    gl->set_reset_status_override([&] { return injected; });
    CHECK(gl->graphics_reset_status() == ui::kInnocentContextReset);

    injected = ui::kGuiltyContextReset;
    CHECK(gl->graphics_reset_status() == ui::kGuiltyContextReset);

    gl->set_reset_status_override({});
    CHECK(gl->graphics_reset_status() == GL_NO_ERROR);
}

TEST_CASE("gl robustness: recovery rebuilds renderer and forgets old texture handles") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    constexpr std::size_t mib = std::size_t{1} << 20U;
    CHECK(ui::Renderer::atlas_bytes() == mib);

    const std::array<std::uint8_t, 4> red{255, 0, 0, 255};
    const std::array<std::uint8_t, 4> green{0, 255, 0, 255};
    std::unique_ptr<ui::Texture> old_tex = ui::Texture::make(1, 1, red);
    REQUIRE(old_tex != nullptr);
    CHECK(old_tex->valid());

    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
    renderer.draw_image(*old_tex, {0, 0, 40, 40});
    renderer.draw_text("M", 50, 10, 28, ui::Color::rgb(0xFFFFFF));
    renderer.end_frame();
    CHECK(read_pixel(20, kHeight - 20) == red);
    CHECK(glGetError() == GL_NO_ERROR);

    // Inject a graphics reset and recover through ResetRecovery.
    GLenum injected = ui::kInnocentContextReset;
    gl->set_reset_status_override([&] { return injected; });
    ui::ResetRecovery recovery{3, 10s};
    int fatal_calls = 0;
    const auto outcome = recovery.handle(
        gl->graphics_reset_status(), ui::ResetRecovery::Clock::now(),
        [&] {
            renderer.abandon_gl();
            if (!gl->recreate()) {
                return false;
            }
            renderer.recreate();
            injected = GL_NO_ERROR;
            return true;
        },
        [&] { ++fatal_calls; });

    CHECK(outcome == ui::ResetRecovery::Outcome::recovered);
    CHECK(fatal_calls == 0);
    CHECK(gl->graphics_reset_status() == GL_NO_ERROR);
    CHECK_FALSE(old_tex->valid());
    CHECK(ui::Renderer::atlas_bytes() == mib);

    // Allocate a replacement texture in the new context (which may reuse the same numeric GL id
    // as old_tex), then destroy old_tex and confirm ~Texture() did not delete the new texture.
    const std::unique_ptr<ui::Texture> new_tex = ui::Texture::make(1, 1, green);
    REQUIRE(new_tex != nullptr);
    CHECK(new_tex->valid());
    old_tex.reset();
    CHECK(glIsTexture(new_tex->id()) == GL_TRUE);

    // Drawing with the rebuilt renderer (boxes, images, text) works cleanly on the new context.
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
    renderer.draw_image(*new_tex, {0, 0, 40, 40});
    renderer.draw_text("M", 50, 10, 28, ui::Color::rgb(0xFFFFFF));
    renderer.end_frame();
    CHECK(read_pixel(20, kHeight - 20) == green);

    std::vector<std::uint8_t> glyph(static_cast<std::size_t>(40) * 40 * 4);
    glReadPixels(50, kHeight - 50, 40, 40, GL_RGBA, GL_UNSIGNED_BYTE, glyph.data());
    int white_pixels = 0;
    for (std::size_t i = 0; i < glyph.size(); i += 4) {
        if (glyph[i] == 255 && glyph[i + 3] == 255) {
            ++white_pixels;
        }
    }
    CHECK(white_pixels > 20);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("gl robustness: thumbnails and Quick Look recreate textures after context loss") {
    constexpr std::int32_t width = 640;
    constexpr std::int32_t height = 400;
    const std::unique_ptr<ui::Offscreen> gl = offscreen(width, height);
    if (!gl) {
        return;
    }

    nordend::test::TempDir dir;
    nordend::test::TempDir cache_dir;
    const fs::path image = dir.path / "photo.png";
    fs::copy_file(image_data() / "blocks.png", image);

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    const auto mime = nordend::fs::MimeDatabase::load();
    const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_dir.path, "nordend-test");

    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    ui::IconSet icons{fonts};

    // Thumbnails: upload before reset, drop on context loss, reload cleanly after reset.
    int arrived = 0;
    views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    REQUIRE(thumbnails.get(image, 1, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));
    const ui::Texture* const before_thumb = thumbnails.get(image, 1, nordend::thumbs::Size::normal);
    REQUIRE(before_thumb != nullptr);
    const std::uint64_t before_serial = before_thumb->serial();
    CHECK(thumbnails.usage().textures == 1);
    CHECK(thumbnails.texture_bytes() > 0);
    thumbnails.end_frame();

    // Browser + Quick Look: open on photo.png and upload its image texture.
    views::Browser browser{loop, pool, watcher, mime, [] {}, [](ui::CursorShape /*shape*/) {},
                           cache};
    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        for (const nordend::fs::Entry& entry : folder.entries()) {
            if (folder.mime_of(entry) == nordend::fs::kUnknownMime) {
                return false;
            }
        }
        return !browser.loading();
    }));
    const auto draw_browser = [&] {
        renderer.begin_frame(width, height, 1.0F, ui::Color::rgb(0x000000));
        browser.draw(renderer, {0.0F, 0.0F, width, height}, nordend::theme::Palette{}, icons,
                     views::Browser::Clock::now());
        renderer.end_frame();
    };
    ui::KeyEvent key;
    key.keysym = XKB_KEY_Down;
    browser.key(key, views::Browser::Clock::now());
    key.keysym = XKB_KEY_space;
    browser.key(key, views::Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));
    draw_browser();
    REQUIRE(browser.quick_look().is_open());
    CHECK(browser.quick_look().usage().texture_bytes > 0);
    CHECK(glGetError() == GL_NO_ERROR);

    // Simulated GPU reset: recreate context + renderer and invalidate all texture caches.
    renderer.abandon_gl();
    REQUIRE(gl->recreate());
    renderer.recreate();
    thumbnails.on_context_lost();
    browser.on_context_lost();

    CHECK(thumbnails.usage().textures == 0);
    CHECK(thumbnails.texture_bytes() == 0);
    CHECK(browser.quick_look().usage().texture_bytes == 0);

    // Thumbnails reloads from the disk cache and uploads a fresh texture on the new context.
    REQUIRE(thumbnails.get(image, 1, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    const ui::Texture* const after_thumb = thumbnails.get(image, 1, nordend::thumbs::Size::normal);
    REQUIRE(after_thumb != nullptr);
    CHECK(after_thumb->valid());
    CHECK(after_thumb->serial() != before_serial);
    CHECK(glIsTexture(after_thumb->id()) == GL_TRUE);
    thumbnails.end_frame();

    // Quick Look reloads and uploads its sharp image texture on the new context.
    REQUIRE(run_until(loop, [&] { return !browser.quick_look().loading(); }));
    draw_browser();
    CHECK(browser.quick_look().is_open());
    CHECK(browser.quick_look().usage().texture_bytes > 0);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("gl robustness: multiple resets recover within limit and stop cleanly once exceeded") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen(64, 64);
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    ui::ResetRecovery recovery{3, 10s};

    GLenum injected = GL_NO_ERROR;
    gl->set_reset_status_override([&] { return injected; });

    int recoveries = 0;
    int fatals = 0;
    const auto trigger = [&](ui::ResetRecovery::TimePoint when, GLenum status) {
        injected = status;
        return recovery.handle(
            gl->graphics_reset_status(), when,
            [&] {
                ++recoveries;
                renderer.abandon_gl();
                if (!gl->recreate()) {
                    return false;
                }
                renderer.recreate();
                injected = GL_NO_ERROR;
                return true;
            },
            [&] {
                renderer.abandon_gl();
                ++fatals;
            });
    };

    const ui::ResetRecovery::TimePoint t0 = ui::ResetRecovery::Clock::now();

    // Three resets within 10 s all recover cleanly and keep rendering functional.
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(trigger(t0 + std::chrono::seconds{i}, ui::kInnocentContextReset) ==
              ui::ResetRecovery::Outcome::recovered);
        renderer.begin_frame(64, 64, 1.0F, ui::Color::rgb(0x112233));
        renderer.fill_rect({4, 4, 20, 20}, ui::Color::rgb(0x00FF00));
        renderer.end_frame();
        CHECK(glGetError() == GL_NO_ERROR);
    }
    CHECK(recoveries == 3);
    CHECK(fatals == 0);

    // Fourth reset within the same 10 s window exceeds the limit and requests clean shutdown
    // without attempting another recreate.
    CHECK(trigger(t0 + 4s, ui::kGuiltyContextReset) == ui::ResetRecovery::Outcome::fatal);
    CHECK(recoveries == 3);
    CHECK(fatals == 1);
}

TEST_CASE("gl robustness: resize guard skips null window or fatal context loss") {
    int dummy = 0;
    int calls = 0;
    std::int32_t resized_w = 0;
    std::int32_t resized_h = 0;
    const auto resize = [&](int* win, std::int32_t w, std::int32_t h) {
        CHECK(win == &dummy);
        ++calls;
        resized_w = w;
        resized_h = h;
    };

    CHECK(ui::resize_egl_window(false, &dummy, 640, 480, resize));
    CHECK(calls == 1);
    CHECK(resized_w == 640);
    CHECK(resized_h == 480);

    CHECK_FALSE(ui::resize_egl_window(false, static_cast<int*>(nullptr), 800, 600, resize));
    CHECK(calls == 1);

    CHECK_FALSE(ui::resize_egl_window(true, &dummy, 1024, 768, resize));
    CHECK(calls == 1);

    // Calling Renderer methods after abandon_gl() is a safe no-op without a GL context.
    const std::unique_ptr<ui::Offscreen> gl = offscreen(32, 32);
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.abandon_gl();
    CHECK(renderer.max_texture_size() == 0);
    renderer.begin_frame(32, 32, 1.0F, ui::Color::rgb(0x000000));
    renderer.fill_background({0, 0, 32, 32}, ui::Color::rgb(0x111111));
    renderer.fill_rect({2, 2, 10, 10}, ui::Color::rgb(0x00FF00));
    renderer.draw_text("A", 4, 4, 14, ui::Color::rgb(0xFFFFFF));
    renderer.push_clip({0, 0, 16, 16});
    renderer.pop_clip();
    renderer.end_frame();
}

TEST_CASE("gl robustness: drag icon pass detects resets and marks dirty without redrawing") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen(64, 64);
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};

    struct DragCase {
        std::pair<bool, EGLint> bind_result{true, EGL_SUCCESS};
        std::pair<bool, EGLint> swap_result{true, EGL_SUCCESS};
        GLenum reset_status{GL_NO_ERROR};
        std::pair<bool, EGLint> restore_result{true, EGL_SUCCESS};
    };

    const auto run_case = [&](const DragCase& cfg) {
        ui::ResetRecovery recovery{3, 10s};
        GLenum injected = cfg.reset_status;
        gl->set_reset_status_override([&] { return injected; });

        struct Stats {
            bool ok{false};
            int rendered{0};
            int detached{0};
            int destroyed{0};
            int restored{0};
            int recoveries{0};
            int dirty{0};
            GLenum lost_status{GL_NO_ERROR};
        } stats;

        const ui::DragIconOps ops{
            .make_icon_current = [&] { return cfg.bind_result; },
            .render =
                [&] {
                    ++stats.rendered;
                    renderer.begin_frame(64, 64, 1.0F, ui::Color::rgb(0x000000));
                    renderer.fill_rect({4, 4, 16, 16}, ui::Color::rgb(0xFFFFFF));
                    renderer.end_frame();
                },
            .swap_icon = [&] { return cfg.swap_result; },
            .reset_status = [&] { return gl->graphics_reset_status(); },
            .restore_main_current =
                [&] {
                    ++stats.restored;
                    return cfg.restore_result;
                },
            .detach = [&] { ++stats.detached; },
            .destroy_icon_surface = [&] { ++stats.destroyed; },
            .on_context_lost =
                [&](GLenum status) {
                    stats.lost_status = status;
                    const auto outcome = recovery.handle(
                        status, ui::ResetRecovery::Clock::now(),
                        [&] {
                            ++stats.recoveries;
                            renderer.abandon_gl();
                            if (!gl->recreate()) {
                                return false;
                            }
                            renderer.recreate();
                            injected = GL_NO_ERROR;
                            return true;
                        },
                        [&] { renderer.abandon_gl(); });
                    return outcome == ui::ResetRecovery::Outcome::recovered;
                },
            .mark_dirty = [&] { ++stats.dirty; },
        };
        stats.ok = ui::run_drag_icon_pass(ops);
        gl->set_reset_status_override({});
        return stats;
    };

    // Healthy drag icon pass succeeds without destroying the icon surface or marking dirty.
    {
        const auto s = run_case({});
        CHECK(s.ok);
        CHECK(s.rendered == 1);
        CHECK(s.restored == 1);
        CHECK(s.destroyed == 0);
        CHECK(s.recoveries == 0);
        CHECK(s.dirty == 0);
    }

    // eglMakeCurrent on icon fails with EGL_CONTEXT_LOST -> destroys icon, recovers, marks dirty.
    {
        const auto s = run_case({.bind_result = {false, EGL_CONTEXT_LOST}});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 0);
        CHECK(s.destroyed == 1);
        CHECK(s.recoveries == 1);
        CHECK(s.lost_status == ui::kUnknownContextReset);
        CHECK(s.dirty == 1);
    }

    // eglMakeCurrent on icon fails with a non-reset error -> destroys icon and restores main.
    {
        const auto s = run_case({.bind_result = {false, EGL_BAD_ALLOC}});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 0);
        CHECK(s.destroyed == 1);
        CHECK(s.restored == 1);
        CHECK(s.recoveries == 0);
        CHECK(s.dirty == 0);
    }

    // eglSwapBuffers succeeds, then glGetGraphicsResetStatus reports innocent reset.
    {
        const auto s = run_case({.reset_status = ui::kInnocentContextReset});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 1);
        CHECK(s.detached == 1);
        CHECK(s.destroyed == 1);
        CHECK(s.restored == 0);
        CHECK(s.recoveries == 1);
        CHECK(s.lost_status == ui::kInnocentContextReset);
        CHECK(s.dirty == 1);
    }

    // eglSwapBuffers fails with EGL_CONTEXT_LOST.
    {
        const auto s = run_case({.swap_result = {false, EGL_CONTEXT_LOST}});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 1);
        CHECK(s.detached == 1);
        CHECK(s.destroyed == 1);
        CHECK(s.recoveries == 1);
        CHECK(s.dirty == 1);
    }

    // Restoring main eglMakeCurrent fails with EGL_CONTEXT_LOST.
    {
        const auto s = run_case({.restore_result = {false, EGL_CONTEXT_LOST}});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 1);
        CHECK(s.detached == 1);
        CHECK(s.destroyed == 1);
        CHECK(s.restored == 1);
        CHECK(s.recoveries == 1);
        CHECK(s.lost_status == ui::kUnknownContextReset);
        CHECK(s.dirty == 1);
    }

    // Restoring main eglMakeCurrent fails with a non-reset error -> cleans up without recovery.
    {
        const auto s = run_case({.restore_result = {false, EGL_BAD_SURFACE}});
        CHECK_FALSE(s.ok);
        CHECK(s.rendered == 1);
        CHECK(s.detached == 1);
        CHECK(s.destroyed == 1);
        CHECK(s.recoveries == 0);
        CHECK(s.dirty == 0);
    }
    CHECK(glGetError() == GL_NO_ERROR);
}
