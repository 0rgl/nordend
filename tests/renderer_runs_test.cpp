#include <GLES3/gl3.h>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>

#include "glyph_atlas.hpp"
#include "nordend/ui/color.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/texture.hpp"

namespace ui = nordend::ui;

namespace {

constexpr std::int32_t kWidth = 240;
constexpr std::int32_t kHeight = 40;

std::unique_ptr<ui::Offscreen> offscreen(std::int32_t width = kWidth,
                                         std::int32_t height = kHeight) {
    try {
        return std::make_unique<ui::Offscreen>(width, height);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return nullptr;
    }
}

}  // namespace

TEST_CASE("renderer: a line in several colours, by the bytes each glyph comes from") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
    // "MMMM" white, "éééé" (two bytes each: bytes 4 to 12) red.
    const std::array runs{ui::ColorRun{.start = 4, .end = 12, .color = ui::Color::rgb(0xFF0000)}};
    const float width =
        renderer.draw_text_runs("MMMMéééé", 4.0F, 4.0F, 24.0F, ui::Color::rgb(0xFFFFFF), runs, 0.0F,
                                ui::Ellipsis::end, ui::Typeface::monospace);
    renderer.end_frame();
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
    glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    // Monospace: the colour changes halfway along the text.
    const float half = 4.0F + (width / 2.0F);
    int white_left = 0;
    int white_right = 0;
    int red_left = 0;
    int red_right = 0;
    for (std::int32_t y = 0; y < kHeight; ++y) {
        for (std::int32_t x = 0; x < kWidth; ++x) {
            const std::size_t at =
                ((static_cast<std::size_t>(y) * kWidth) + static_cast<std::size_t>(x)) * 4;
            const bool white = pixels[at] > 128 && pixels[at + 1] > 128;
            const bool red = pixels[at] > 128 && pixels[at + 1] < 64;
            const bool left = static_cast<float>(x) < half - 2.0F;
            const bool right = static_cast<float>(x) > half + 2.0F;
            white_left += white && left ? 1 : 0;
            white_right += white && right ? 1 : 0;
            red_left += red && left ? 1 : 0;
            red_right += red && right ? 1 : 0;
        }
    }
    CHECK(white_left > 50);
    CHECK(red_right > 50);
    CHECK(white_right == 0);
    CHECK(red_left == 0);
}

TEST_CASE("renderer: background alpha does not accumulate or fade foreground content") {
    for (const float scale : {1.0F, 1.25F, 1.5F, 2.0F}) {
        CAPTURE(scale);
        const auto physical = [scale](float value) {
            return static_cast<int>(std::lround(value * scale));
        };
        const auto gl = offscreen(physical(kWidth), physical(kHeight));
        if (!gl) {
            return;
        }
        ui::FontSystem fonts;
        ui::Renderer renderer{fonts};
        const std::array<std::uint8_t, 4> texel{255, 0, 0, 255};
        const std::unique_ptr<ui::Texture> texture = ui::Texture::make(1, 1, texel);
        REQUIRE(texture != nullptr);
        for (const float opacity : {0.0F, 0.7F, 1.0F}) {
            CAPTURE(opacity);
            renderer.begin_frame(physical(kWidth), physical(kHeight), scale,
                                 ui::Color::rgb(0xFFFFFF), 0.0F, opacity);
            renderer.fill_background({0, 0, 80, 40}, ui::Color::rgb(0x00FF00));
            renderer.push_clip({0, 0, 40, 40});
            renderer.fill_background({0, 0, 80, 40}, ui::Color::rgb(0x0000FF));
            renderer.pop_clip();
            renderer.draw_image(*texture, {80, 0, 40, 40});
            renderer.fill_rect({120, 0, 40, 40}, ui::Color::rgb(0xFF0000));
            renderer.draw_text("M", 165, 0, 32, ui::Color::rgb(0xFFFFFF));
            renderer.end_frame();
            const auto pixel = [&](float x) {
                std::array<std::uint8_t, 4> rgba{};
                glReadPixels(physical(x), physical(20), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                             rgba.data());
                return rgba;
            };
            const auto blue = pixel(20);
            const auto green = pixel(60);
            const auto clear = pixel(230);
            for (const auto rgba : {blue, green, clear}) {
                CHECK(static_cast<float>(rgba[3]) ==
                      doctest::Approx(static_cast<double>(opacity) * 255).epsilon(0.005));
            }
            CHECK(blue[0] == 0);
            CHECK(blue[1] == 0);
            CHECK(blue[2] == blue[3]);
            CHECK(green[0] == 0);
            CHECK(green[1] == green[3]);
            CHECK(green[2] == 0);
            CHECK(clear[0] == clear[3]);
            CHECK(clear[1] == clear[3]);
            CHECK(clear[2] == clear[3]);
            CHECK(pixel(100) == texel);
            CHECK(pixel(140) == texel);
            std::vector<std::uint8_t> glyph(static_cast<std::size_t>(physical(40) * physical(40)) *
                                            4);
            glReadPixels(physical(160), 0, physical(40), physical(40), GL_RGBA, GL_UNSIGNED_BYTE,
                         glyph.data());
            int solid_glyph_pixels = 0;
            for (std::size_t i = 0; i < glyph.size(); i += 4) {
                if (glyph[i] == 255 && glyph[i + 3] == 255) {
                    ++solid_glyph_pixels;
                }
            }
            CHECK(solid_glyph_pixels > 20);
            CHECK(glGetError() == GL_NO_ERROR);
        }
    }
}

TEST_CASE("renderer: adjacent translucent panels meet at fractional pixel boundaries") {
    const auto gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    for (const float scale : {1.25F, 1.5F}) {
        CAPTURE(scale);
        renderer.begin_frame(kWidth, kHeight, scale, ui::Color::rgb(0xFF0000), 0.0F, 0.7F);
        renderer.fill_background({0, 0, 39, 30}, ui::Color::rgb(0x00FF00));
        renderer.fill_background({39, 0, 40, 30}, ui::Color::rgb(0x0000FF));
        renderer.end_frame();
        const int boundary = static_cast<int>(std::lround(39 * scale));
        for (int x = boundary - 2; x <= boundary + 2; ++x) {
            std::array<std::uint8_t, 4> rgba{};
            glReadPixels(x, kHeight - 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            CHECK(rgba[0] == 0);  // no uncovered red seam
            CHECK(rgba[3] == doctest::Approx(0.7 * 255).epsilon(0.005));
            // Green left of the boundary, blue from it on.
            const bool left = x < boundary;
            CHECK((left ? rgba[1] : rgba[2]) == rgba[3]);
            CHECK((left ? rgba[2] : rgba[1]) == 0);
        }
    }
}

TEST_CASE("renderer: the text atlas starts small and grows once; the color one comes when needed") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen();
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    constexpr std::size_t mib = std::size_t{1} << 20;
    const auto draw = [&](const char* text, float size) {
        renderer.begin_frame(kWidth, kHeight, 1.0F, ui::Color::rgb(0x000000));
        renderer.draw_text(text, 4.0F, 4.0F, size, ui::Color::rgb(0xFFFFFF));
        renderer.end_frame();
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
        glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    CHECK(ui::Renderer::atlas_bytes() == mib);
    const std::vector<std::uint8_t> before = draw("Atlas", 24.0F);
    CHECK(ui::Renderer::atlas_bytes() == mib);

    // Large glyphs fill 1024x1024: it starts over at 2048x2048, and draws the same.
    draw("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 240.0F);
    CHECK(ui::Renderer::atlas_bytes() == 4 * mib);
    CHECK(draw("Atlas", 24.0F) == before);

    // A color glyph, when a color font is installed, makes the color atlas.
    const ui::TextLayout& emoji = fonts.layout("\U0001F600", 24.0F, 1.0F);
    REQUIRE_FALSE(emoji.glyphs.empty());
    const ui::GlyphBitmap bitmap =
        fonts.rasterize(emoji.glyphs.front().font, emoji.glyphs.front().glyph, 24.0F);
    const bool color = bitmap.color && bitmap.width > 0 && bitmap.height > 0;
    draw("\U0001F600", 24.0F);
    CHECK(ui::Renderer::atlas_bytes() == (color ? 8 * mib : 4 * mib));
}

TEST_CASE("renderer: damage is what changed since the last frame, by tiles") {
    constexpr std::int32_t width = 256;
    constexpr std::int32_t height = 128;
    const std::unique_ptr<ui::Offscreen> gl = offscreen(width, height);
    if (!gl) {
        return;
    }
    ui::FontSystem fonts;
    ui::Renderer renderer{fonts};
    const std::array<std::uint8_t, 4> red{255, 0, 0, 255};
    const std::unique_ptr<ui::Texture> first = ui::Texture::make(1, 1, red);
    const std::unique_ptr<ui::Texture> second = ui::Texture::make(1, 1, red);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);

    struct Scene {
        std::uint32_t clear{0xFFFFFF};
        std::uint32_t box{0x000000};
        std::uint32_t clipped{0x000000};
        const ui::Texture* image{nullptr};
    };

    const auto draw = [&](const Scene& scene) {
        renderer.begin_frame(width, height, 1.0F, ui::Color::rgb(scene.clear));
        renderer.fill_rect({10, 10, 20, 20}, ui::Color::rgb(scene.box));
        renderer.push_clip({128, 64, 64, 64});
        renderer.fill_rect({0, 0, 256, 128}, ui::Color::rgb(scene.clipped));
        renderer.pop_clip();
        renderer.draw_text("Tiles", 70, 4, 13, ui::Color::rgb(0x000000));
        renderer.draw_image(*scene.image, {200, 70, 40, 40});
        renderer.end_frame();
        return std::vector<ui::PixelRect>{renderer.damage().begin(), renderer.damage().end()};
    };
    const ui::PixelRect whole{.x = 0, .y = 0, .width = width, .height = height};
    Scene scene{.image = first.get()};
    CHECK(draw(scene) == std::vector{whole});  // the first frame
    CHECK(draw(scene).empty());

    scene.box = 0x0000FF;  // a box in the first tile
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 0, .y = 0, .width = 64, .height = 64}});
    CHECK(draw(scene).empty());

    scene.clipped = 0x00FF00;  // a box over everything, clipped to one tile
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 128, .y = 64, .width = 64, .height = 64}});

    scene.image = second.get();  // another texture, the same pixels: GL may reuse ids, not serials
    CHECK(draw(scene) == std::vector{ui::PixelRect{.x = 192, .y = 64, .width = 64, .height = 64}});

    scene.clear = 0xEEEEEE;  // the clear: everything
    CHECK(draw(scene) == std::vector{whole});

    // A drag icon drawn in between, of another size, leaves the window's damage alone.
    renderer.track_damage(false);
    renderer.begin_frame(32, 32, 1.0F, ui::Color::rgb(0x000000));
    renderer.end_frame();
    renderer.track_damage(true);
    CHECK(draw(scene).empty());

    // A frame that never reached the screen: the next one is whole.
    renderer.forget_damage();
    CHECK(draw(scene) == std::vector{whole});
}

TEST_CASE("texture: make refuses empty, mismatched, overflowing and oversized buffers") {
    const std::uint32_t before_max = ui::Texture::max_size();
    {
        const std::unique_ptr<ui::Offscreen> gl = offscreen(16, 16);
        if (!gl) {
            return;
        }
        const std::uint32_t max_side = gl->max_texture_size();
        REQUIRE(max_side > 0);
        CHECK(ui::Texture::max_size() == max_side);

        const std::vector<std::uint8_t> small(63, 255);
        const std::vector<std::uint8_t> large(65, 255);
        const std::vector<std::uint8_t> valid(32, 200);

        // Zero dimensions.
        CHECK(ui::Texture::make(0, 0, {}) == nullptr);
        CHECK(ui::Texture::make(0, 4, {}) == nullptr);
        CHECK(ui::Texture::make(4, 0, {}) == nullptr);
        CHECK(ui::Texture::make(0, 4, valid) == nullptr);
        CHECK(ui::Texture::make(4, 0, valid) == nullptr);

        // Buffer smaller or larger than width * height * 4.
        CHECK(ui::Texture::make(4, 4, small) == nullptr);
        CHECK(ui::Texture::make(4, 4, large) == nullptr);

        // width * height * 4 overflowing size_t (0x80000000 * 0x80000000 * 4 wraps 64-bit to 0).
        CHECK_FALSE(ui::Texture::valid_rgba_size(0x80000000U, 0x80000000U, 0));
        CHECK(ui::Texture::make(0x80000000U, 0x80000000U, {}) == nullptr);
        CHECK(ui::Texture::make(std::numeric_limits<std::uint32_t>::max(),
                                std::numeric_limits<std::uint32_t>::max(), {}) == nullptr);
        CHECK(ui::Texture::make(65536U, 16384U, {}) == nullptr);

        // Dimensions exceeding an explicit or context GL_MAX_TEXTURE_SIZE limit.
        CHECK(ui::Texture::make(4, 2, valid, 3) == nullptr);
        CHECK(ui::Texture::make(4, 2, valid, 1) == nullptr);
        if (max_side <= 65536U) {
            const std::vector<std::uint8_t> oversized((std::size_t{max_side} + 1) * 4, 255);
            CHECK(ui::Texture::make(max_side + 1, 1, oversized, max_side) == nullptr);
            CHECK(ui::Texture::make(1, max_side + 1, oversized, max_side) == nullptr);
        }

        // Valid image produces a texture with expected metadata and no GL errors.
        const std::unique_ptr<ui::Texture> texture = ui::Texture::make(4, 2, valid, max_side);
        REQUIRE(texture != nullptr);
        CHECK(texture->width() == 4);
        CHECK(texture->height() == 2);
        CHECK(texture->id() != 0);
        CHECK(texture->serial() != 0);
        CHECK(texture->bytes() == std::size_t{4} * 2 * 4 * 4 / 3);
        CHECK(glGetError() == GL_NO_ERROR);
    }
    // Offscreen restores the previous worker snapshot on exit so tests stay order-independent.
    CHECK(ui::Texture::max_size() == before_max);
}

TEST_CASE("texture: mipmaps option controls min filter and reported byte size") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen(16, 16);
    if (!gl) {
        return;
    }
    const std::uint32_t max_side = gl->max_texture_size();
    const std::vector<std::uint8_t> pixels(std::size_t{4} * 2 * 4, 200);

    const std::unique_ptr<ui::Texture> with_mips = ui::Texture::make(4, 2, pixels, max_side);
    REQUIRE(with_mips != nullptr);
    CHECK(with_mips->has_mipmaps());
    CHECK(with_mips->bytes() == std::size_t{4} * 2 * 4 * 4 / 3);
    GLint min_filter = 0;
    GLint mag_filter = 0;
    glBindTexture(GL_TEXTURE_2D, with_mips->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &mag_filter);
    CHECK(min_filter == GL_LINEAR_MIPMAP_LINEAR);
    CHECK(mag_filter == GL_LINEAR);

    const std::unique_ptr<ui::Texture> without_mips =
        ui::Texture::make(4, 2, pixels, max_side, ui::Mipmaps::no);
    REQUIRE(without_mips != nullptr);
    CHECK_FALSE(without_mips->has_mipmaps());
    CHECK(without_mips->bytes() == std::size_t{4} * 2 * 4);
    min_filter = 0;
    mag_filter = 0;
    glBindTexture(GL_TEXTURE_2D, without_mips->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &mag_filter);
    CHECK(min_filter == GL_LINEAR);
    CHECK(mag_filter == GL_LINEAR);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("glyph atlas: insert refuses invalid bitmaps and respects max texture size") {
    const std::unique_ptr<ui::Offscreen> gl = offscreen(16, 16);
    if (!gl) {
        return;
    }
    const std::uint32_t max_side = gl->max_texture_size();
    REQUIRE(max_side > 0);

    ui::GlyphAtlas atlas{GL_R8, GL_RED, 1, max_side};
    const std::vector<std::uint8_t> glyph(16, 255);
    std::int32_t x = -1;
    std::int32_t y = -1;

    CHECK_FALSE(atlas.insert(0, 4, glyph.data(), glyph.size(), x, y));
    CHECK_FALSE(atlas.insert(4, 0, glyph.data(), glyph.size(), x, y));
    CHECK_FALSE(atlas.insert(-1, 4, glyph.data(), glyph.size(), x, y));
    CHECK_FALSE(atlas.insert(4, -1, glyph.data(), glyph.size(), x, y));
    CHECK_FALSE(atlas.insert(4, 4, nullptr, glyph.size(), x, y));
    CHECK_FALSE(atlas.insert(4, 4, glyph.data(), 15, x, y));
    CHECK_FALSE(atlas.insert(std::numeric_limits<std::int32_t>::max(), 1, glyph.data(),
                             glyph.size(), x, y));
    CHECK_FALSE(
        atlas.insert(atlas.size(), 1, glyph.data(), static_cast<std::size_t>(atlas.size()), x, y));

    CHECK(atlas.insert(4, 4, glyph.data(), glyph.size(), x, y));
    CHECK(x == 0);
    CHECK(y == 0);

    // Atlas dimensions clamp both start and max size to the GPU texture limit.
    ui::GlyphAtlas capped{GL_R8, GL_RED, 1, 512};
    CHECK(capped.start_size() == 512);
    CHECK(capped.max_size() == 512);
    CHECK(capped.size() == 512);
    capped.clear();
    CHECK(capped.size() == 512);

    // A failed insert that would wrap past the bottom leaves the current shelf usable.
    const std::vector<std::uint8_t> tall(std::size_t{500} * 500, 255);
    CHECK(capped.insert(200, 300, tall.data(), tall.size(), x, y));
    CHECK(x == 0);
    CHECK(y == 0);
    CHECK_FALSE(capped.insert(400, 300, tall.data(), tall.size(), x, y));
    CHECK(capped.insert(100, 100, tall.data(), tall.size(), x, y));
    CHECK(x == 201);
    CHECK(y == 0);

    ui::GlyphAtlas mid{GL_R8, GL_RED, 1, 1536};
    CHECK(mid.start_size() == 1024);
    CHECK(mid.max_size() == 1536);
    CHECK(mid.size() == 1024);
    mid.clear();
    CHECK(mid.size() == 1536);

    // Creating a zero-sized atlas binds its own texture and does not alter another texture's
    // filter.
    const std::array<std::uint8_t, 4> texel{255, 0, 0, 255};
    const std::unique_ptr<ui::Texture> img = ui::Texture::make(1, 1, texel, max_side);
    REQUIRE(img != nullptr);
    glBindTexture(GL_TEXTURE_2D, img->id());
    ui::GlyphAtlas empty{GL_R8, GL_RED, 1, 0};
    CHECK(empty.size() == 0);
    CHECK_FALSE(empty.insert(1, 1, glyph.data(), glyph.size(), x, y));
    GLint min_filter = 0;
    glBindTexture(GL_TEXTURE_2D, img->id());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &min_filter);
    CHECK(min_filter == GL_LINEAR_MIPMAP_LINEAR);
    CHECK(glGetError() == GL_NO_ERROR);
}
