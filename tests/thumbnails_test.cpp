#include "nordend/views/thumbnails.hpp"

#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/formats/image/load.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/texture.hpp"
#include "nordend/views/folder.hpp"
#include "nordend/views/info_pane.hpp"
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

TEST_CASE("thumbnails: is_video_mime matches video/* only") {
    nordend::test::TempDir dir;
    const fs::path mime_dir = dir.path / "mime";
    fs::create_directories(mime_dir);
    std::ofstream{mime_dir / "aliases"} << "video/x-matroska video/matroska\n"
                                        << "audio/x-matroska audio/matroska\n";
    std::ofstream{mime_dir / "subclasses"} << "application/x-custom-video video/mp4\n"
                                           << "audio/webm video/webm\n"
                                           << "audio/x-m4r video/mp4\n";
    std::ofstream{mime_dir / "globs2"} << "50:video/mp4:*.mp4\n"
                                       << "50:video/matroska:*.mkv\n"
                                       << "50:video/webm:*.webm\n"
                                       << "50:application/x-custom-video:*.cvideo\n"
                                       << "50:audio/mpeg:*.mp3\n"
                                       << "50:audio/webm:*.weba\n"
                                       << "50:audio/x-m4r:*.m4r\n"
                                       << "50:image/png:*.png\n"
                                       << "50:image/jpeg:*.jpg\n";

    const auto db = nordend::fs::MimeDatabase::load({mime_dir});
    CHECK(nordend::views::is_video_mime(*db, db->find("video/mp4")));
    CHECK(nordend::views::is_video_mime(*db, db->find("video/x-matroska")));
    CHECK(nordend::views::is_video_mime(*db, db->find("video/webm")));

    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("application/x-custom-video")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("image/png")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("image/jpeg")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("audio/mpeg")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("audio/webm")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, db->find("audio/x-m4r")));
    CHECK_FALSE(nordend::views::is_video_mime(*db, nordend::fs::kUnknownMime));
    CHECK_FALSE(nordend::views::is_video_mime(*db, nordend::fs::MimeDatabase::kTextPlain));
    CHECK_FALSE(nordend::views::is_video_mime(*db, nordend::fs::MimeDatabase::kDirectory));
    CHECK_FALSE(nordend::views::is_video_mime(*db, nordend::fs::MimeDatabase::kZeroSize));
}

TEST_CASE("thumbnails: lookup() reads cache only, remembers misses per mtime, and never writes") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const fs::path cache_root = dir.path / "cache";
    const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_root, "nordend-test");

    const fs::path video_hit = dir.path / "hit.mp4";
    const fs::path video_miss = dir.path / "miss.mkv";
    const fs::path image_file = dir.path / "photo.png";
    std::ofstream{video_hit, std::ios::binary} << "video bytes";
    std::ofstream{video_miss, std::ios::binary} << "video bytes";
    fs::copy_file(kData / "blocks.png", image_file);

    const auto write_cached = [&](const fs::path& file, nordend::thumbs::Size size,
                                  std::uint32_t width, std::uint32_t height) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::Image img{.width = width, .height = height, .rgba = {}};
        img.rgba.assign(std::size_t{width} * height * 4, 180);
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
        return st.st_mtime;
    };

    const std::int64_t hit_mtime = write_cached(video_hit, nordend::thumbs::Size::large, 256, 144);

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    using nordend::thumbs::Size;

    // Video without a cached thumbnail: one lookup, then misses stay remembered across frames.
    CHECK(thumbnails.lookup(video_miss, 100, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));
    CHECK_FALSE(thumbnails.loading());
    CHECK_FALSE(fs::exists(cache_root / "fail"));
    CHECK_FALSE(fs::exists(cache->path_for(video_miss, Size::normal)));

    // Subsequent frames with the same (file, mtime, size) start no worker jobs.
    for (int frame = 0; frame < 3; ++frame) {
        CHECK(thumbnails.lookup(video_miss, 100, Size::normal) == nullptr);
        CHECK_FALSE(thumbnails.loading());
        thumbnails.end_frame();
    }
    CHECK(arrived == 1);

    // Once a thumbnail appears and mtime changes, lookup reads it.
    const std::int64_t miss_mtime = write_cached(video_miss, Size::normal, 128, 72);
    CHECK(thumbnails.lookup(video_miss, 100, Size::normal) == nullptr);  // old mtime still cached
    CHECK_FALSE(thumbnails.loading());
    thumbnails.end_frame();
    CHECK(thumbnails.lookup(video_miss, miss_mtime, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    const nordend::ui::Texture* const miss_tex =
        thumbnails.lookup(video_miss, miss_mtime, Size::normal);
    REQUIRE(miss_tex != nullptr);
    CHECK(miss_tex->width() == 128);
    CHECK(miss_tex->height() == 72);
    thumbnails.end_frame();

    // Video with only a large cached thumbnail satisfies a normal lookup, downscaled to normal and
    // reported as Size::normal through peek().
    CHECK(thumbnails.lookup(video_hit, hit_mtime, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 3; }));
    const nordend::ui::Texture* const hit_tex =
        thumbnails.lookup(video_hit, hit_mtime, Size::normal);
    REQUIRE(hit_tex != nullptr);
    CHECK(hit_tex->width() == 128);
    CHECK(hit_tex->height() == 72);
    const auto peeked = thumbnails.peek(video_hit, hit_mtime);
    REQUIRE(peeked.has_value());
    const auto& ready = *peeked;  // NOLINT(bugprone-unchecked-optional-access): REQUIRE above
    CHECK(ready.texture == hit_tex);
    CHECK(ready.size == Size::normal);
    CHECK(ready.full_width == 1920);
    CHECK(ready.full_height == 1080);
    thumbnails.end_frame();

    // Images continue through get() and generate cached thumbnails normally.
    CHECK(thumbnails.get(image_file, 0, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 4; }));
    CHECK(thumbnails.get(image_file, 0, Size::normal) != nullptr);
    CHECK(fs::exists(cache->path_for(image_file, Size::normal)));
    thumbnails.end_frame();
}

TEST_CASE("thumbnails: end_frame() evicts least recently used failed slots beyond cap") {
    nordend::test::TempDir dir;
    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::array<fs::path, 3> videos{dir.path / "a.mp4", dir.path / "b.mp4",
                                         dir.path / "c.mp4"};
    for (const fs::path& file : videos) {
        std::ofstream{file, std::ios::binary} << "video";
    }

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; },
                                          nordend::views::Thumbnails::kUploadBytesPerFrame, 2};
    using nordend::thumbs::Size;

    // Frame 1: a misses.
    CHECK(thumbnails.lookup(videos[0], 1, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));

    // Frame 2: b misses (a is now older than b).
    CHECK(thumbnails.lookup(videos[1], 1, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    CHECK(thumbnails.usage().slots == 2);

    // Frame 3: touch a so b becomes least recently used, and request c (3rd miss).
    CHECK(thumbnails.lookup(videos[0], 1, Size::normal) == nullptr);
    CHECK(thumbnails.lookup(videos[2], 1, Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 3; }));

    // Frame 4: draw only c (so a and b are eligible for eviction). b is oldest and gets evicted.
    CHECK(thumbnails.lookup(videos[2], 1, Size::normal) == nullptr);
    thumbnails.end_frame();
    CHECK(thumbnails.usage().slots == 2);

    // a and c are still remembered (no worker job); b was evicted and starts a new lookup.
    CHECK(thumbnails.lookup(videos[0], 1, Size::normal) == nullptr);
    CHECK(thumbnails.lookup(videos[2], 1, Size::normal) == nullptr);
    CHECK_FALSE(thumbnails.loading());
    CHECK(thumbnails.lookup(videos[1], 1, Size::normal) == nullptr);
    CHECK(thumbnails.loading());
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 4; }));

    // Never evicts failed slots that were used in the current frame (all 3 used this frame).
    CHECK(thumbnails.lookup(videos[0], 1, Size::normal) == nullptr);
    CHECK(thumbnails.lookup(videos[1], 1, Size::normal) == nullptr);
    CHECK(thumbnails.lookup(videos[2], 1, Size::normal) == nullptr);
    thumbnails.end_frame();
    CHECK(thumbnails.usage().slots == 3);
}

TEST_CASE("thumbnails: refused texture upload is remembered and not retried every frame") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    nordend::test::TempDir dir;
    const fs::path file = dir.path / "bad.png";
    fs::copy_file(kData / "blocks.png", file);

    std::atomic<int> calls{0};
    const LoaderGuard restore_loader;

    nordend::picture::set_loader([&calls](const nordend::picture::LoadRequest& /*request*/) {
        ++calls;
        nordend::picture::Loaded loaded;
        // Truncated pixel buffer: width * height * 4 is 1024, buffer has 4 bytes.
        loaded.image.width = 16;
        loaded.image.height = 16;
        loaded.image.rgba = {255, 0, 0, 255};
        return loaded;
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::array<fs::path, 1> skipped{dir.path};
    cache->set_skipped(skipped);
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};

    CHECK(thumbnails.get(file, 0, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));

    // Upload fails cleanly, clears pixels, and marks the slot failed.
    CHECK(thumbnails.get(file, 0, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    CHECK_FALSE(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 0);
    CHECK(thumbnails.usage().pixel_bytes == 0);
    CHECK(thumbnails.texture_bytes() == 0);
    CHECK(calls.load() == 1);

    // Subsequent frames neither retry the worker nor attempt another upload.
    for (int frame = 0; frame < 3; ++frame) {
        CHECK(thumbnails.get(file, 0, nordend::thumbs::Size::normal) == nullptr);
        thumbnails.end_frame();
        CHECK_FALSE(thumbnails.loading());
    }
    CHECK(calls.load() == 1);
    CHECK(arrived == 1);
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("thumbnails: oversized image is scaled down on a worker before GPU upload") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(16, 16);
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
    const fs::path file = dir.path / "wide.png";
    fs::copy_file(kData / "blocks.png", file);

    const LoaderGuard restore_loader;

    nordend::picture::set_loader([max_side](const nordend::picture::LoadRequest& /*request*/) {
        nordend::picture::Loaded loaded;
        loaded.image.width = max_side + 64;
        loaded.image.height = 4;
        loaded.image.rgba.assign(std::size_t{loaded.image.width} * loaded.image.height * 4, 200);
        return loaded;
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::array<fs::path, 1> skipped{dir.path};
    cache->set_skipped(skipped);
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};

    CHECK(thumbnails.get(file, 0, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));

    const nordend::ui::Texture* const tex = thumbnails.get(file, 0, nordend::thumbs::Size::normal);
    REQUIRE(tex != nullptr);
    CHECK(tex->width() <= max_side);
    CHECK(tex->height() <= max_side);
    thumbnails.end_frame();
    CHECK(glGetError() == GL_NO_ERROR);
}

TEST_CASE("thumbnails: fuse.gvfsd-fuse skips share reads, reuses cache, leaves nfs4 alone") {
    nordend::test::TempDir dir;
    const fs::path gvfs_dir = dir.path / "gvfs" / "smb-share:server=nas,share=photos";
    const fs::path nfs_dir = dir.path / "nfs";
    const fs::path local_dir = dir.path / "local";
    fs::create_directories(gvfs_dir);
    fs::create_directories(nfs_dir);
    fs::create_directories(local_dir);
    const fs::path gvfs_img = gvfs_dir / "a.png";
    // Not created on disk: proves cache reuse on fuse.gvfsd-fuse never stats or reads the share.
    const fs::path gvfs_cached = gvfs_dir / "cached.png";
    const fs::path nfs_img = nfs_dir / "b.png";
    const fs::path local_img = local_dir / "c.png";
    fs::copy_file(kData / "blocks.png", gvfs_img);
    fs::copy_file(kData / "blocks.png", nfs_img);
    fs::copy_file(kData / "blocks.png", local_img);

    const fs::path mountinfo = dir.path / "mountinfo";
    std::ofstream{mountinfo} << "22 1 0:21 / / rw - ext4 /dev/sda1 rw\n"
                             << "30 22 0:30 / " << (dir.path / "gvfs").string()
                             << " rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
                             << "31 22 0:31 / " << nfs_dir.string()
                             << " rw - nfs4 server:/export rw\n";

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::int64_t cached_mtime = 1'700'000'000;
    {
        nordend::picture::Image img{.width = 64, .height = 48, .rgba = {}};
        img.rgba.assign(std::size_t{64} * 48 * 4, 180);
        const nordend::picture::PngText text{{"Thumb::URI", nordend::thumbs::file_uri(gvfs_cached)},
                                             {"Thumb::MTime", std::to_string(cached_mtime)},
                                             {"Software", "GNOME::ThumbnailFactory"}};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache->path_for(gvfs_cached, nordend::thumbs::Size::normal);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    }

    const LoaderGuard restore_loader;
    std::atomic<int> calls{0};
    nordend::picture::set_loader([&calls](const nordend::picture::LoadRequest& request) {
        calls.fetch_add(1);
        return nordend::formats::image::load(request);
    });

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    thumbnails.set_mountinfo(mountinfo);

    // Uncached file on fuse.gvfsd-fuse: skipped without invoking the decoder.
    CHECK(thumbnails.get(gvfs_img, cached_mtime * 1'000'000'000, nordend::thumbs::Size::normal) ==
          nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 1; }));
    CHECK(calls.load() == 0);
    CHECK(thumbnails.usage().pixel_bytes == 0);

    // Already-cached file on fuse.gvfsd-fuse: loaded from local cache without touching the share.
    CHECK(thumbnails.get(gvfs_cached, cached_mtime * 1'000'000'000,
                         nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    CHECK(calls.load() == 0);
    CHECK(thumbnails.usage().pixel_bytes == std::size_t{64} * 48 * 4);

    // NFS and local ext4 mounts still decode normally.
    CHECK(thumbnails.get(nfs_img, 0, nordend::thumbs::Size::normal) == nullptr);
    CHECK(thumbnails.get(local_img, 0, nordend::thumbs::Size::normal) == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&arrived] { return arrived == 4; }));
    CHECK(calls.load() == 2);
}

TEST_CASE("thumbnails: the file's type reaches the loader, in the cache and in skipped folders") {
    const nordend::test::TempDir dir;
    const fs::path kept = dir.path / "kept.heic";
    const fs::path skipped = dir.path / "skipped" / "photo.heic";
    fs::create_directories(skipped.parent_path());
    fs::copy_file(kData / "blocks.png", kept);
    fs::copy_file(kData / "blocks.png", skipped);

    std::atomic<int> right{0};
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&right](const nordend::picture::LoadRequest& request) {
        right += request.mime == "image/heic" ? 1 : 0;
        return nordend::picture::Loaded{};
    });

    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    const std::array<fs::path, 1> skips{skipped.parent_path()};
    cache->set_skipped(skips);
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    CHECK(thumbnails.get(kept, 0, nordend::thumbs::Size::normal, "image/heic") == nullptr);
    CHECK(thumbnails.get(skipped, 0, nordend::thumbs::Size::normal, "image/heic") == nullptr);
    REQUIRE(run_until(loop, [&arrived] { return arrived == 2; }));
    CHECK(right.load() == 2);
}

TEST_CASE("info pane: fonts get a plain icon with no thumbnail request or failure marker") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(400, 700);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    const nordend::test::TempDir dir;
    const fs::path root = dir.path / "root";
    const fs::path cache_dir = dir.path / "cache";
    fs::create_directories(root);
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "font" / "test.ttf", root / "test.ttf");
    fs::copy_file(fs::path{NORDEND_TEST_DATA} / "font" / "test.otf", root / "test.otf");
    fs::copy_file(kData / "blocks.png", root / "blocks.png");

    std::atomic<int> picture_loads{0};
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&picture_loads](const nordend::picture::LoadRequest& request) {
        if (!request.font) {
            picture_loads.fetch_add(1);
        }
        return nordend::formats::image::load(request);
    });

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_dir, "nordend-test");
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    nordend::views::Folder folder{loop, pool, watcher, nordend::fs::MimeDatabase::load(),
                                  root, [] {}};
    REQUIRE(run_until(loop, [&folder] { return !folder.model().loading(); }));
    // Rows are not drawn here, so sniff ambiguous file types from content first.
    folder.sniff(0, folder.entries().size());
    REQUIRE(run_until(loop, [&folder] {
        return std::ranges::none_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
            return !entry.is_directory() && folder.mime_of(entry) == nordend::fs::kUnknownMime;
        });
    }));
    nordend::views::InfoPane pane{loop, pool, &thumbnails, [] {}};

    const auto draw = [&] {
        renderer.begin_frame(400, 700, 1.0F, {});
        pane.draw(renderer, {0.0F, 0.0F, 300.0F, 700.0F}, nordend::theme::Palette{}, icons, folder,
                  nordend::views::InfoPane::Clock::now());
        thumbnails.end_frame();
        renderer.end_frame();
    };

    for (const char* name : {"test.ttf", "test.otf"}) {
        CAPTURE(name);
        folder.select_name(name);
        draw();
        CHECK(pane.shown_icon() == "typography");
        CHECK_FALSE(thumbnails.loading());
        REQUIRE(run_until(loop, [&] { return !pane.loading() && !thumbnails.loading(); }));
    }
    CHECK(picture_loads.load() == 0);
    int markers = 0;
    std::error_code ignored;
    for (const auto& entry : fs::recursive_directory_iterator{cache_dir, ignored}) {
        if (entry.is_regular_file()) {
            ++markers;
        }
    }
    CHECK(markers == 0);

    // A regular picture still goes through the thumbnail branch; the previous font stays held
    // until blocks.png is ready.
    folder.select_name("blocks.png");
    draw();
    CHECK(pane.shown_icon() == "typography");
    CHECK(thumbnails.loading());
    REQUIRE(run_until(loop, [&] { return arrived == 1 && !pane.loading(); }));
    draw();
    CHECK(pane.shown_name() == "blocks.png");
    CHECK(pane.shown_icon().empty());
    CHECK_FALSE(thumbnails.loading());
    CHECK(picture_loads.load() == 1);
    CHECK(thumbnails.usage().textures == 1);
}

TEST_CASE("info pane: holds previous file until the next one is ready") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(400, 700);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    const nordend::test::TempDir dir;
    const fs::path root = dir.path / "root";
    const fs::path other_root = dir.path / "other";
    const fs::path cache_dir = dir.path / "cache";
    fs::create_directories(root);
    fs::create_directories(other_root);
    std::ofstream{root / "a.txt"} << "alpha\n";
    std::ofstream{root / "b.txt"} << "beta\n";
    std::ofstream{root / "c.txt"} << "gamma\n";
    fs::copy_file(kData / "blocks.png", root / "p1.png");
    fs::copy_file(kData / "blocks.png", root / "p2.png");
    std::ofstream{other_root / "other.txt"} << "other\n";

    struct Gate {
        std::mutex mutex;
        std::condition_variable cv;
        bool block{false};
        bool entered{false};
        bool release{false};
    };

    Gate gate;
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&gate](const nordend::picture::LoadRequest& request) {
        if (!request.font && request.path.filename() == "p2.png") {
            std::unique_lock lock{gate.mutex};
            if (gate.block) {
                gate.entered = true;
                gate.cv.notify_all();
                gate.cv.wait(lock, [&gate] { return gate.release; });
            }
        }
        return nordend::formats::image::load(request);
    });

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto cache = std::make_shared<nordend::thumbs::Cache>(cache_dir, "nordend-test");
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    const auto mime = nordend::fs::MimeDatabase::load();
    nordend::views::Folder folder{loop, pool, watcher, mime, root, [] {}};
    nordend::views::Folder other_folder{loop, pool, watcher, mime, other_root, [] {}};

    struct ReleaseGate {
        Gate& gate;

        ~ReleaseGate() {
            {
                const std::scoped_lock lock{gate.mutex};
                gate.release = true;
            }
            gate.cv.notify_all();
        }
    } const release_gate{gate};

    REQUIRE(run_until(
        loop, [&] { return !folder.model().loading() && !other_folder.model().loading(); }));
    folder.sniff(0, folder.entries().size());
    other_folder.sniff(0, other_folder.entries().size());
    REQUIRE(run_until(loop, [&] {
        const auto ready = [](const nordend::views::Folder& f) {
            return std::ranges::none_of(f.entries(), [&f](const nordend::fs::Entry& entry) {
                return !entry.is_directory() && f.mime_of(entry) == nordend::fs::kUnknownMime;
            });
        };
        return ready(folder) && ready(other_folder);
    }));

    nordend::views::InfoPane pane{loop, pool, &thumbnails, [] {}};
    const auto t0 = nordend::views::InfoPane::Clock::now();
    const auto draw = [&](const nordend::views::Folder& target,
                          nordend::views::InfoPane::Clock::time_point now) {
        renderer.begin_frame(400, 700, 1.0F, {});
        pane.draw(renderer, {0.0F, 0.0F, 300.0F, 700.0F}, nordend::theme::Palette{}, icons, target,
                  now);
        thumbnails.end_frame();
        renderer.end_frame();
    };

    // First file appears immediately, then holds across selection change until summary is ready.
    folder.select_name("a.txt");
    draw(folder, t0);
    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(folder, t0);
    REQUIRE(pane.shown_name() == "a.txt");
    REQUIRE(pane.has_toggle());
    const nordend::ui::Rect sum_rect = pane.sum_link_rect();
    REQUIRE(sum_rect.width > 0.0F);
    CHECK(pane.clickable_at(sum_rect.x + 2.0F, sum_rect.y + 2.0F));

    folder.select_name("b.txt");
    draw(folder, t0);
    CHECK(pane.shown_name() == "a.txt");
    CHECK_FALSE(pane.has_toggle());
    CHECK(pane.sum_link_rect().width == 0.0F);
    CHECK_FALSE(pane.clickable_at(sum_rect.x + 2.0F, sum_rect.y + 2.0F));

    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(folder, t0 + 1ms);
    CHECK(pane.shown_name() == "b.txt");
    CHECK(pane.has_toggle());
    CHECK(pane.sum_link_rect().width > 0.0F);

    // Stepping again while holding does not extend the deadline past the first change.
    const auto step_start = t0 + 5ms;
    folder.select_name("a.txt");
    draw(folder, step_start);
    CHECK(pane.shown_name() == "b.txt");
    folder.select_name("c.txt");
    draw(folder, step_start + 50ms);
    CHECK(pane.shown_name() == "b.txt");
    draw(folder, step_start + nordend::views::InfoPane::kHoldDelay);
    CHECK(pane.shown_name() == "c.txt");
    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(folder, step_start + nordend::views::InfoPane::kHoldDelay + 1ms);
    CHECK(pane.shown_name() == "c.txt");

    // Blocking thumbnail loader: previous photo stays held even if deleted, its texture is kept,
    // and the new photo appears once the hold deadline elapses via now.
    folder.select_name("p1.png");
    draw(folder, t0 + 10ms);
    REQUIRE(run_until(loop, [&] { return arrived == 1 && !pane.loading(); }));
    draw(folder, t0 + 11ms);
    REQUIRE(pane.shown_name() == "p1.png");
    REQUIRE(thumbnails.usage().textures == 1);

    {
        const std::scoped_lock lock{gate.mutex};
        gate.block = true;
    }
    fs::remove(root / "p1.png");
    folder.select_name("p2.png");
    const auto hold_start = t0 + 20ms;
    draw(folder, hold_start);
    CHECK(pane.shown_name() == "p1.png");
    CHECK(thumbnails.loading());
    CHECK(thumbnails.usage().textures == 1);
    REQUIRE(run_until(loop, [&] {
        const std::scoped_lock lock{gate.mutex};
        return gate.entered;
    }));
    // Still held before deadline, and rapid step to another file does not reset the deadline.
    draw(folder, hold_start + 50ms);
    CHECK(pane.shown_name() == "p1.png");
    CHECK(thumbnails.usage().textures == 1);
    draw(folder, hold_start + nordend::views::InfoPane::kHoldDelay);
    CHECK(pane.shown_name() == "p2.png");
    {
        const std::scoped_lock lock{gate.mutex};
        gate.release = true;
    }
    gate.cv.notify_all();
    REQUIRE(run_until(loop, [&] { return arrived == 2 && !pane.loading(); }));
    draw(folder, hold_start + nordend::views::InfoPane::kHoldDelay + 1ms);
    CHECK(pane.shown_name() == "p2.png");

    // Changing folders and multi-selection update immediately without holding.
    other_folder.select_name("other.txt");
    draw(other_folder, hold_start + 200ms);
    CHECK(pane.shown_name() == "other.txt");

    folder.select_name("b.txt");
    draw(folder, hold_start + 210ms);
    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(folder, hold_start + 211ms);
    REQUIRE(pane.shown_name() == "b.txt");

    folder.select_all();
    draw(folder, hold_start + 220ms);
    CHECK(pane.shown_icon() == "files");
    CHECK(pane.shown_name().empty());
}

TEST_CASE("info pane: pauses thumbnail requests under Quick Look without stalling hold") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(400, 700);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }

    const nordend::test::TempDir dir;
    const fs::path root = dir.path / "root";
    fs::create_directories(root);
    fs::copy_file(kData / "blocks.png", root / "p1.png");
    fs::copy_file(kData / "blocks.png", root / "p2.png");

    std::atomic<int> picture_loads{0};
    const LoaderGuard restore_loader;
    nordend::picture::set_loader([&picture_loads](const nordend::picture::LoadRequest& request) {
        if (!request.font) {
            ++picture_loads;
        }
        return nordend::formats::image::load(request);
    });

    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto cache = std::make_shared<nordend::thumbs::Cache>(dir.path / "cache", "nordend-test");
    int arrived = 0;
    nordend::views::Thumbnails thumbnails{pool, cache, [&arrived] { ++arrived; }};
    const auto mime = nordend::fs::MimeDatabase::load();
    nordend::views::Folder folder{loop, pool, watcher, mime, root, [] {}};
    REQUIRE(run_until(loop, [&] { return !folder.model().loading(); }));
    folder.sniff(0, folder.entries().size());
    REQUIRE(run_until(loop, [&] {
        return std::ranges::none_of(folder.entries(), [&folder](const nordend::fs::Entry& entry) {
            return folder.mime_of(entry) == nordend::fs::kUnknownMime;
        });
    }));

    nordend::views::InfoPane pane{loop, pool, &thumbnails, [] {}};
    const auto t0 = nordend::views::InfoPane::Clock::now();
    const auto draw = [&](nordend::views::InfoPane::Clock::time_point now) {
        renderer.begin_frame(400, 700, 1.0F, {});
        pane.draw(renderer, {0.0F, 0.0F, 300.0F, 700.0F}, nordend::theme::Palette{}, icons, folder,
                  now);
        thumbnails.end_frame();
        renderer.end_frame();
    };

    // Pre-load p1.png so peek() can reuse it while paused.
    const auto& p1 = folder.entries()[0];
    REQUIRE(thumbnails.get(folder.path_of(p1), p1.modified_ns, nordend::thumbs::Size::normal,
                           "image/png") == nullptr);
    thumbnails.end_frame();
    REQUIRE(run_until(loop, [&] { return arrived == 1; }));
    REQUIRE(thumbnails.get(folder.path_of(p1), p1.modified_ns, nordend::thumbs::Size::normal,
                           "image/png") != nullptr);
    thumbnails.end_frame();

    // Paused: reuses p1.png via peek(), starts no thumbnail for p2.png, and hold ends with summary.
    pane.set_thumbnails_paused(true);
    folder.select_name("p1.png");
    draw(t0);
    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(t0 + 1ms);
    CHECK(pane.shown_name() == "p1.png");
    CHECK(picture_loads.load() == 1);

    folder.select_name("p2.png");
    draw(t0 + 10ms);
    CHECK_FALSE(thumbnails.loading());
    CHECK(pane.shown_name() == "p1.png");
    REQUIRE(run_until(loop, [&] { return !pane.loading(); }));
    draw(t0 + 11ms);
    CHECK(pane.shown_name() == "p2.png");
    CHECK(picture_loads.load() == 1);

    // Unpausing requests p2.png's thumbnail normally.
    pane.set_thumbnails_paused(false);
    draw(t0 + 20ms);
    CHECK(thumbnails.loading());
    REQUIRE(run_until(loop, [&] { return arrived == 2 && !pane.loading(); }));
    CHECK(picture_loads.load() == 2);
}
