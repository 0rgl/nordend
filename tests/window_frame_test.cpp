#include <GLES3/gl3.h>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/ui/color.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/window.hpp"

namespace ui = nordend::ui;
using ui::WindowFrame;

TEST_CASE("window frame: only around a window drawing its own decorations, free on every side") {
    CHECK(WindowFrame::margin({}, true, true) == WindowFrame::kMargin);
    CHECK(WindowFrame::margin({.activated = false}, true, true) == WindowFrame::kMargin);
    CHECK(WindowFrame::margin({}, false, true) == 0);  // the compositor's decorations
    CHECK(WindowFrame::margin({}, true, false) == 0);  // not asked for
    CHECK(WindowFrame::margin({.maximized = true}, true, true) == 0);
    CHECK(WindowFrame::margin({.fullscreen = true}, true, true) == 0);
    CHECK(WindowFrame::margin({.tiled_left = true}, true, true) == 0);
    CHECK(WindowFrame::margin({.tiled_bottom = true}, true, true) == 0);
}

TEST_CASE("window size: unmaximizing with 0x0 configure restores the remembered normal size") {
    ui::ConfiguredSize size{
        .width = 1000, .height = 700, .normal_width = 1000, .normal_height = 700};

    // Opened maximized: compositor sends the screen size, normal size stays 1000x700.
    size.apply(1920, 1040, {.maximized = true});
    CHECK(size.width == 1920);
    CHECK(size.height == 1040);

    // A 0x0 configure while still maximized keeps the maximized size.
    size.apply(0, 0, {.maximized = true});
    CHECK(size.width == 1920);
    CHECK(size.height == 1040);

    // Unmaximized with 0x0 ("client chooses"): returns to 1000x700.
    size.apply(0, 0, {});
    CHECK(size.width == 1000);
    CHECK(size.height == 700);

    // Floating resize updates the remembered normal size; tiling does not.
    size.apply(1200, 800, {});
    CHECK(size.width == 1200);
    CHECK(size.height == 800);
    size.apply(960, 1040, {.tiled_left = true});
    CHECK(size.width == 960);
    CHECK(size.height == 1040);
    size.apply(0, 0, {});
    CHECK(size.width == 1200);
    CHECK(size.height == 800);
}

namespace {

constexpr std::int32_t kWidth = 200;
constexpr std::int32_t kHeight = 140;
constexpr float kMargin = 24.0F;

struct Pixels {
    std::vector<std::uint8_t> rgba = std::vector<std::uint8_t>(
        static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight) * 4);

    // (x, y) from the top-left, as the window is laid out.
    [[nodiscard]] std::array<std::uint8_t, 4> at(std::int32_t x, std::int32_t y) const {
        const std::size_t i =
            ((static_cast<std::size_t>(kHeight - 1 - y) * kWidth) + static_cast<std::size_t>(x)) *
            4;
        return {rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    }
};

std::unique_ptr<ui::Offscreen> offscreen() {
    try {
        return std::make_unique<ui::Offscreen>(kWidth, kHeight);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

}  // namespace

TEST_CASE("window frame: the content inside the margin, rounded, a shadow behind") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0xFF0000), kMargin);
    // (0, 0) is the content's top-left: a green square there lands inside the margin.
    renderer.fill_rect({20.0F, 20.0F, 10.0F, 10.0F}, ui::Color::rgb(0x00FF00));
    // A clip is the content's too.
    renderer.push_clip({0.0F, 50.0F, 4.0F, 4.0F});
    renderer.fill_rect({0.0F, 0.0F, 200.0F, 200.0F}, ui::Color::rgb(0x0000FF));
    renderer.pop_clip();
    WindowFrame::draw(renderer, true);
    renderer.end_frame();
    Pixels pixels;
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());

    const auto m = static_cast<std::int32_t>(kMargin);
    // The content: opaque, red, with the square and the clipped fill moved by the margin.
    CHECK(pixels.at(m + 40, m + 40) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    CHECK(pixels.at(m + 25, m + 25) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    CHECK(pixels.at(m + 2, m + 52) == std::array<std::uint8_t, 4>{0, 0, 255, 255});
    CHECK(pixels.at(m + 2, m + 56) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    // Mid-edge, the content keeps its very first pixel.
    CHECK(pixels.at(m, kHeight / 2) == std::array<std::uint8_t, 4>{255, 0, 0, 255});

    // The rounded corner: its very corner pixel is no longer red, but shadow.
    const auto corner = pixels.at(m, m);
    CHECK(corner[0] < 40);
    CHECK(corner[3] < 128);
    // Outside the edge: the outline and the shadow, dark and translucent.
    const auto outside = pixels.at(m - 1, kHeight / 2);
    CHECK(outside[3] > 30);
    CHECK(outside[3] < 255);
    CHECK(outside[0] == outside[2]);  // black, premultiplied: grey levels only
    // Below the window the shadow falls further than above it.
    CHECK(pixels.at(kWidth / 2, kHeight - m + 6)[3] > pixels.at(kWidth / 2, m - 6)[3]);
    // The buffer's own corner: clear.
    CHECK(pixels.at(0, 0)[3] == 0);
}

TEST_CASE("window frame: square corners keep the content, the outline and the shadow") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0xFF0000), kMargin);
    WindowFrame::draw(renderer, true, 0.0F);
    renderer.end_frame();
    Pixels pixels;
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());

    const auto m = static_cast<std::int32_t>(kMargin);
    // Every corner pixel of the content stays, opaque.
    for (const auto& [x, y] :
         std::array<std::array<std::int32_t, 2>, 4>{{{m, m},
                                                     {kWidth - m - 1, m},
                                                     {m, kHeight - m - 1},
                                                     {kWidth - m - 1, kHeight - m - 1}}}) {
        CAPTURE(x);
        CAPTURE(y);
        CHECK(pixels.at(x, y) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    }
    // Outside: the outline along the edge and the shadow past the corner.
    CHECK(pixels.at(m - 1, kHeight / 2)[3] > 30);
    CHECK(pixels.at(m - 1, m - 1)[3] > 0);
    CHECK(pixels.at(kWidth - m, kHeight - m)[3] > 0);
    CHECK(pixels.at(0, 0)[3] == 0);
}

TEST_CASE("window frame: none without a margin") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0xFF0000));
    WindowFrame::draw(renderer, true);
    renderer.end_frame();
    Pixels pixels;
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());
    CHECK(pixels.at(0, 0) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    CHECK(pixels.at(kWidth - 1, kHeight - 1) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
}

TEST_CASE("window frame: translucent content does not reveal the outline or shadow") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    for (const float scale : {1.0F, 1.25F, 1.5F, 2.0F}) {
        CAPTURE(scale);
        const auto m = static_cast<std::int32_t>(std::lround(kMargin * scale));
        const auto r = static_cast<std::int32_t>(WindowFrame::kRadius * scale);
        for (const float opacity : {0.0F, 0.5F, 1.0F}) {
            CAPTURE(opacity);
            for (const bool active : {false, true}) {
                CAPTURE(active);
                renderer.begin_frame(kWidth, kHeight, scale, ui::Color::rgb(0xFF0000), kMargin,
                                     opacity);
                // A background replacement uses content coordinates, too.
                renderer.fill_background({0, 0, 200, 140}, ui::Color::rgb(0x00FF00));
                renderer.fill_rect({20, 12, 4, 4}, ui::Color::rgb(0x0000FF));
                WindowFrame::draw(renderer, active);
                renderer.end_frame();
                Pixels pixels;
                glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());
                // The first content pixel at every straight edge, and inside a rounded corner.
                for (const auto& [x, y] :
                     std::array<std::array<std::int32_t, 2>, 5>{{{m, kHeight / 2},
                                                                 {kWidth - m - 1, kHeight / 2},
                                                                 {kWidth / 2, m},
                                                                 {kWidth / 2, kHeight - m - 1},
                                                                 {m + (r / 2), m + (r / 3)}}}) {
                    CAPTURE(x);
                    CAPTURE(y);
                    const auto pixel = pixels.at(x, y);
                    CHECK(pixel[0] == 0);
                    CHECK(pixel[1] == pixel[3]);
                    CHECK(pixel[2] == 0);
                    CHECK(pixel[3] ==
                          doctest::Approx(static_cast<double>(opacity) * 255).epsilon(0.005));
                }
                CHECK(
                    pixels.at(m + static_cast<int>(22 * scale), m + static_cast<int>(14 * scale)) ==
                    std::array<std::uint8_t, 4>{0, 0, 255, 255});
                CHECK(pixels.at(m - 1, kHeight / 2)[3] > 0);           // outline survives
                CHECK(pixels.at(kWidth / 2, kHeight - m + 6)[3] > 0);  // shadow survives
                CHECK(pixels.at(0, 0)[3] == 0);                        // buffer margin stays clear
                CHECK(pixels.at(kWidth - 1, kHeight - 1)[3] == 0);
                CHECK(glGetError() == GL_NO_ERROR);
            }
        }
    }
}

TEST_CASE("window frame: the zoom enlarges the content, not the margin, corners or shadow") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    const auto draw = [&](float zoom) {
        renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0xFF0000), kMargin);
        renderer.set_zoom(zoom);
        CHECK(renderer.scale() == zoom);
        renderer.fill_rect({10.0F, 10.0F, 5.0F, 5.0F}, ui::Color::rgb(0x00FF00));
        WindowFrame::draw(renderer, true);
        renderer.end_frame();
        Pixels pixels;
        glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.rgba.data());
        return pixels;
    };
    const Pixels plain = draw(1.0F);
    const Pixels zoomed = draw(2.0F);

    const auto m = static_cast<std::int32_t>(kMargin);
    // At zoom 2 the square covers 20 to 30 past the margin; at 1, 10 to 15.
    CHECK(zoomed.at(m + 21, m + 21) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    CHECK(zoomed.at(m + 29, m + 29) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
    CHECK(zoomed.at(m + 31, m + 31) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    CHECK(plain.at(m + 16, m + 16) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    // The margin, the rounded corner and the shadow: the very same pixels.
    for (const auto& [x, y] :
         std::array<std::array<std::int32_t, 2>, 5>{{{0, 0},
                                                     {m, m},
                                                     {m - 1, kHeight / 2},
                                                     {kWidth / 2, kHeight - m + 6},
                                                     {kWidth - m, kHeight - m}}}) {
        CAPTURE(x);
        CAPTURE(y);
        CHECK(zoomed.at(x, y) == plain.at(x, y));
    }
}
