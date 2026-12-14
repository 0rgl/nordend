#include "nordend/views/thumbnails.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/offscreen.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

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

}  // namespace

TEST_CASE("picture: premultiply multiplies the color by alpha, rounded, and keeps alpha") {
    nordend::picture::Image image{
        .width = 4,
        .height = 1,
        .rgba = {200, 100, 50, 255, 200, 100, 50, 128, 255, 255, 255, 0, 255, 1, 254, 1}};
    nordend::picture::premultiply(image);
    CHECK(image.rgba ==
          std::vector<std::uint8_t>{200, 100, 50, 255, 100, 50, 25, 128, 0, 0, 0, 0, 1, 0, 1, 1});
}

TEST_CASE("thumbnails: a frame uploads up to its budget, the rest comes in the next frames") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const std::array files{dir.path / "a.png", dir.path / "b.png"};
    for (const fs::path& file : files) {
        fs::copy_file(kData / "blocks.png", file);
    }
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{
        pool, std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test"),
        [&arrived] { ++arrived; }, 1};
    const auto get = [&](const fs::path& file) {
        return thumbnails.get(file, 0, nordend::thumbs::Size::normal);
    };

    CHECK(get(files[0]) == nullptr);
    CHECK(get(files[1]) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    CHECK(thumbnails.loading());

    // Over the budget of one byte, a frame still uploads one; the other asks for a frame.
    CHECK(get(files[0]) != nullptr);
    CHECK(get(files[1]) == nullptr);
    CHECK(arrived == 3);
    thumbnails.end_frame();
    CHECK(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 1);

    CHECK(get(files[0]) != nullptr);
    CHECK(get(files[1]) != nullptr);
    thumbnails.end_frame();
    CHECK_FALSE(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 2);
    CHECK(thumbnails.usage().pixel_bytes == 0);
}

TEST_CASE(
    "thumbnails: peek returns the largest uploaded texture without starting or cancelling "
    "jobs") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const fs::path file_a = dir.path / "a.png";
    const fs::path file_b = dir.path / "b.png";
    const fs::path file_c = dir.path / "c.png";
    {
        nordend::picture::Image img{.width = 200, .height = 120, .rgba = {}};
        img.rgba.assign(std::size_t{200} * 120 * 4, 180);
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, {});
        for (const fs::path& file : {file_a, file_b, file_c}) {
            std::ofstream{file, std::ios::binary}.write(
                reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
                static_cast<std::streamsize>(png.size()));
        }
    }

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    using nordend::thumbs::Size;

    // Nothing before anything is uploaded, and peek starts no jobs or slots.
    CHECK_FALSE(thumbnails.peek(file_a, 0).has_value());
    CHECK_FALSE(thumbnails.loading());
    CHECK(thumbnails.usage().slots == 0);

    // Ask for normal: while pixels are still waiting to upload, peek returns nothing and does not
    // upload them.
    CHECK(thumbnails.get(file_a, 0, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));
    CHECK_FALSE(thumbnails.peek(file_a, 0).has_value());
    CHECK(thumbnails.usage().textures == 0);

    // Once uploaded by get(), peek returns normal with the original image dimensions.
    const nordend::ui::Texture* const normal_tex = thumbnails.get(file_a, 0, Size::normal);
    REQUIRE(normal_tex != nullptr);
    const auto p_normal = thumbnails.peek(file_a, 0);
    REQUIRE(p_normal.has_value());
    const auto& normal = *p_normal;  // NOLINT(bugprone-unchecked-optional-access): REQUIRE above
    CHECK(normal.texture == normal_tex);
    CHECK(normal.size == Size::normal);
    CHECK(normal.full_width == 200);
    CHECK(normal.full_height == 120);
    CHECK_FALSE(thumbnails.peek(file_a, 999).has_value());  // different mtime
    thumbnails.end_frame();

    // Upload large and x_large: peek always prefers the largest uploaded size.
    CHECK(thumbnails.get(file_a, 0, Size::large) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    const nordend::ui::Texture* const large_tex = thumbnails.get(file_a, 0, Size::large);
    REQUIRE(large_tex != nullptr);
    const auto p_large = thumbnails.peek(file_a, 0);
    REQUIRE(p_large.has_value());
    const auto& large = *p_large;  // NOLINT(bugprone-unchecked-optional-access): REQUIRE above
    CHECK(large.texture == large_tex);
    CHECK(large.size == Size::large);
    CHECK(large.full_width == 200);
    CHECK(large.full_height == 120);
    thumbnails.end_frame();

    CHECK(thumbnails.get(file_a, 0, Size::x_large) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 3; }));
    const nordend::ui::Texture* const xl_tex = thumbnails.get(file_a, 0, Size::x_large);
    REQUIRE(xl_tex != nullptr);
    const auto p_xl = thumbnails.peek(file_a, 0);
    REQUIRE(p_xl.has_value());
    const auto& xl = *p_xl;  // NOLINT(bugprone-unchecked-optional-access): REQUIRE above
    CHECK(xl.texture == xl_tex);
    CHECK(xl.size == Size::x_large);
    thumbnails.end_frame();

    // Peeking other files neither starts new jobs nor cancels an in-flight grid request.
    CHECK(thumbnails.get(file_b, 0, Size::normal) == nullptr);
    CHECK(thumbnails.peek(file_a, 0).has_value());
    CHECK_FALSE(thumbnails.peek(file_b, 0).has_value());
    CHECK_FALSE(thumbnails.peek(file_c, 0).has_value());
    thumbnails.end_frame();
    CHECK(thumbnails.loading());
    REQUIRE(run_until(loop, [&arrived] { return arrived == 4; }));
    CHECK(thumbnails.get(file_b, 0, Size::normal) != nullptr);
    thumbnails.end_frame();
    CHECK_FALSE(thumbnails.loading());
    CHECK_FALSE(thumbnails.peek(file_c, 0).has_value());

    // Shown dimensions from X-Nordend::Image::Width/Height travel through peek() as well.
    struct stat st{};
    REQUIRE(::stat(file_c.c_str(), &st) == 0);
    {
        nordend::picture::Image img{.width = 128, .height = 85, .rgba = {}};
        img.rgba.assign(std::size_t{128} * 85 * 4, 180);
        const nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(file_c)},
                                             {"Thumb::MTime", std::to_string(st.st_mtime)},
                                             {"Thumb::Image::Width", "6000"},
                                             {"Thumb::Image::Height", "4000"},
                                             {"X-Nordend::Image::Width", "1616"},
                                             {"X-Nordend::Image::Height", "1080"}};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache->path_for(file_c, Size::normal);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    }
    CHECK(thumbnails.get(file_c, st.st_mtime, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 5; }));
    REQUIRE(thumbnails.get(file_c, st.st_mtime, Size::normal) != nullptr);
    const auto p_raw = thumbnails.peek(file_c, st.st_mtime);
    REQUIRE(p_raw.has_value());
    const auto& raw = *p_raw;  // NOLINT(bugprone-unchecked-optional-access): REQUIRE above
    CHECK(raw.full_width == 6000);
    CHECK(raw.full_height == 4000);
    CHECK(raw.shown_width == 1616);
    CHECK(raw.shown_height == 1080);
    thumbnails.end_frame();
}
