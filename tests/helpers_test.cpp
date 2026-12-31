#include "nordend/isolate/helpers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <ios>
#include <limits>
#include <memory>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include <doctest/doctest.h>

#include "nordend/archive/archive.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/formats/image/load.hpp"
#include "nordend/formats/image/photo.hpp"
#include "nordend/formats/text/read.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/text/text.hpp"
#include "protocol.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace image = nordend::formats::image;
namespace picture = nordend::picture;
namespace isolate = nordend::isolate;
namespace text = nordend::text;
using nordend::test::TempDir;
using picture::Failure;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

isolate::HelperOptions real(std::size_t max_helpers = 4) {
    isolate::HelperOptions options;
    options.program = NORDEND_PREVIEW_HELPER;
    options.max_helpers = max_helpers;
    return options;
}

isolate::HelperOptions fake(const char* mode) {
    isolate::HelperOptions options;
    options.program = NORDEND_FAKE_HELPER;
    options.args = {mode};
    options.max_helpers = 1;
    options.timeout = std::chrono::milliseconds{300};
    return options;
}

// Sets back, when it goes, what the other tests use: the image family in this process.
struct Back {
    Back() = default;
    Back(const Back&) = delete;
    Back& operator=(const Back&) = delete;
    Back(Back&&) = delete;
    Back& operator=(Back&&) = delete;

    ~Back() {
        picture::set_loader([](const picture::LoadRequest& r) { return image::load(r); });
        picture::set_info_loader([](const fs::path& path, std::string_view /*mime*/) {
            return image::read_photo_info(path);
        });
    }
};

picture::LoadRequest request(const fs::path& path, std::uint32_t side = 128) {
    return {.path = path, .max_width = side, .max_height = side};
}

// a.txt and docs (three files) of pax.tar extracted into destination, the entries read by
// helpers' sequence; the errors without the names they start with.
nordend::fs::TransferResult extract_through(const std::shared_ptr<isolate::Helpers>& helpers,
                                            const fs::path& destination) {
    nordend::archive::set_sequence_opener([helpers](const fs::path& path,
                                                    nordend::archive::Format format,
                                                    std::function<bool()> stopped) {
        return isolate::Helpers::open_sequence(helpers, path, format, std::move(stopped));
    });
    nordend::fs::forget_archive_trees();
    const nordend::core::CancelToken token;
    nordend::fs::TransferResult result =
        nordend::fs::run_extract({.kind = nordend::fs::TransferKind::copy,
                                  .source = fs::path{NORDEND_TEST_DATA} / "archive" / "pax.tar",
                                  .names = {"a.txt", "docs"},
                                  .destination = destination,
                                  .force_copy = false,
                                  .extract_into = {}},
                                 token, {});
    nordend::archive::set_sequence_opener({});
    for (std::string& error : result.errors) {
        error.erase(0, error.find(": ") + 2);
    }
    return result;
}

// One gzip member.
std::string gzipped(const std::string& bytes) {
    z_stream z{};
    REQUIRE(deflateInit2(&z, 1, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::string member(deflateBound(&z, static_cast<uLong>(bytes.size())), '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));  // NOLINT: zlib's API
    z.avail_in = static_cast<uInt>(bytes.size());
    z.next_out = reinterpret_cast<Bytef*>(member.data());  // NOLINT: zlib's API
    z.avail_out = static_cast<uInt>(member.size());
    REQUIRE(deflate(&z, Z_FINISH) == Z_STREAM_END);
    member.resize(z.total_out);
    deflateEnd(&z);
    return member;
}

std::size_t files_under(const fs::path& folder) {
    return static_cast<std::size_t>(std::ranges::count_if(
        fs::recursive_directory_iterator{folder},
        [](const fs::directory_entry& entry) { return entry.is_regular_file(); }));
}

}  // namespace

// The TTF has a Bulgarian Unicode style before its English Microsoft record.
// The OTF has no English name records and maps its only outline to U+E000, exercising
// both the first-name fallback and the glyph fallback for symbol fonts.
TEST_CASE("helpers: TrueType and CFF specimens include names and respect the requested bounds") {
    isolate::Helpers helpers{real(1)};
    for (const auto file : {"test.ttf", "test.otf"}) {
        CAPTURE(file);
        auto ask = request(fs::path{NORDEND_TEST_DATA} / "font" / file, 640);
        ask.font = true;
        ask.max_height = 300;
        const auto loaded = helpers.load(ask);
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.specimen_caption == "Nord Test   Regular   Version 1.23");
        CHECK(loaded.image.width == 480);
        CHECK(loaded.image.height == 300);
        CHECK(std::ranges::any_of(loaded.image.rgba, [](auto byte) { return byte < 255; }));
    }
}

TEST_CASE("helpers: malformed, web and oversized fonts fail without losing the helper") {
    TempDir dir;
    isolate::Helpers helpers{real(1)};
    auto ask = request(dir.path / "bad.ttf");
    ask.font = true;
    for (const auto bytes : {"", "OTTOtruncated", "wOFFunsupported", "wOF2unsupported"}) {
        dir.write("bad.ttf", bytes);
        const auto loaded = helpers.load(ask);
        CHECK(loaded.failure == Failure::damaged);
        CHECK(loaded.image.rgba.empty());
        CHECK(loaded.specimen_caption.empty());
    }
    fs::resize_file(ask.path, 16 * 1024 * 1024);
    CHECK(helpers.load(ask).failure == Failure::damaged);
    fs::resize_file(ask.path, 16 * 1024 * 1024 + 1);
    CHECK(helpers.load(ask).failure == Failure::too_large);
    CHECK(helpers.load(request(kData / "blocks.png")).failure == Failure::none);
}

TEST_CASE("helpers: the helper makes the same pictures as this process") {
    isolate::Helpers helpers{real()};
    for (const char* name : {"blocks.png", "blocks.jpg", "blocks.gif", "blocks.webp", "blocks.jxl",
                             "blocks-orient6.jpg", "shot.jpg", "with-thumbnail.jpg",
                             "tiff-preview.tif", "truncated.jpg"}) {
        INFO(name);
        const picture::Loaded there = helpers.load(request(kData / name));
        const picture::Loaded here = image::load(request(kData / name));
        CHECK(there.failure == here.failure);
        CHECK(there.detail == here.detail);
        CHECK(there.from_preview == here.from_preview);
        CHECK(there.full_width == here.full_width);
        CHECK(there.full_height == here.full_height);
        CHECK(there.shown_width == here.shown_width);
        CHECK(there.shown_height == here.shown_height);
        CHECK(there.image.width == here.image.width);
        CHECK(there.image.rgba == here.image.rgba);
    }
    CHECK(helpers.running() == 1);  // one after the other: one helper did it all
}

TEST_CASE("helpers: shown dimensions round-trip over IPC and out-of-range values clamp to zero") {
    {
        isolate::Helpers helpers{fake("shown-ok")};
        const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.full_width == 6000);
        CHECK(loaded.full_height == 4000);
        CHECK(loaded.shown_width == 1616);
        CHECK(loaded.shown_height == 1080);
    }
    {
        isolate::Helpers helpers{fake("shown-bad-range")};
        const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.full_width == 6000);
        CHECK(loaded.full_height == 4000);
        CHECK(loaded.shown_width == 0);
        CHECK(loaded.shown_height == 0);
    }
    {
        isolate::Helpers helpers{fake("shown-half")};
        const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.full_width == 0);
        CHECK(loaded.full_height == 0);
        CHECK(loaded.shown_width == 0);
        CHECK(loaded.shown_height == 0);
    }
}

TEST_CASE("helpers: jumps_queue reaches the engine in the picture request") {
    isolate::Helpers helpers{fake("report-flags")};
    picture::LoadRequest ask = request(kData / "blocks.png");
    const picture::Loaded normal = helpers.load(ask);
    REQUIRE(normal.failure == Failure::none);
    CHECK(normal.full_width == 1);

    ask.jumps_queue = true;
    const picture::Loaded priority = helpers.load(ask);
    REQUIRE(priority.failure == Failure::none);
    CHECK(priority.full_width == 2);
}

TEST_CASE("helpers: a photo's information from the helper") {
    isolate::Helpers helpers{real(1)};
    for (const char* name : {"shot.jpg", "with-thumbnail.jpg", "blocks.png", "truncated.jpg"}) {
        INFO(name);
        const picture::PhotoInfo there = helpers.photo_info(kData / name);
        const picture::PhotoInfo here = image::read_photo_info(kData / name);
        CHECK(there.width == here.width);
        CHECK(there.height == here.height);
        CHECK(there.camera == here.camera);
        CHECK(there.lens == here.lens);
        CHECK(there.exposure_time == here.exposure_time);
        CHECK(there.aperture == here.aperture);
        CHECK(there.iso == here.iso);
        CHECK(there.taken == here.taken);
        CHECK(there.software == here.software);
        CHECK(there.rating == here.rating);
    }
    const picture::PhotoInfo shot = helpers.photo_info(kData / "shot.jpg");
    CHECK(shot.camera == "OM-1");
    CHECK_FALSE(shot.rating);  // shot.jpg.xmp is not read (2e-4)
    CHECK(helpers.photo_info(kData / "missing.jpg").camera.empty());
}

TEST_CASE("helpers: a photo's information travels whole, and nonsense is refused") {
    picture::PhotoInfo info;
    info.width = 5220;
    info.height = 3912;
    info.camera = "OM-1";
    info.lens = std::string(400, 'L');  // cut at 255 bytes
    info.rating = -1;
    const std::vector<std::byte> bytes = isolate::protocol::encode_info(info);
    const std::optional<picture::PhotoInfo> decoded = isolate::protocol::decode_info(bytes);
    REQUIRE(decoded.has_value());
    const picture::PhotoInfo back = decoded.value_or(picture::PhotoInfo{});
    CHECK(back.width == 5220);
    CHECK(back.camera == "OM-1");
    CHECK(back.lens == std::string(255, 'L'));
    CHECK(back.rating == -1);
    CHECK_FALSE(isolate::protocol::decode_info(std::span{bytes}.first(bytes.size() - 1)));
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    CHECK_FALSE(isolate::protocol::decode_info(longer));
    CHECK_FALSE(isolate::protocol::decode_info({}));
}

TEST_CASE("helpers: never more helpers than allowed, every request answered") {
    isolate::Helpers helpers{real(2)};
    std::vector<std::future<picture::Loaded>> results;
    results.reserve(12);
    for (int i = 0; i < 12; ++i) {
        results.push_back(std::async(std::launch::async, [&helpers] {
            return helpers.load(request(kData / "shot.jpg", 256));
        }));
    }
    for (std::future<picture::Loaded>& result : results) {
        const picture::Loaded got = result.get();
        INFO(got.detail);
        CHECK(got.failure == Failure::none);
    }
    CHECK(helpers.running() <= 2);
}

TEST_CASE("helpers: an idle helper is closed and waited for, then replaced unseen") {
    isolate::HelperOptions options = real(1);
    options.idle = std::chrono::milliseconds{50};
    isolate::Helpers helpers{options};
    CHECK(helpers.load(request(kData / "blocks.png")).failure == Failure::none);
    CHECK(helpers.running() == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    CHECK(helpers.running() == 0);  // closed by Nordend and waited for: no zombie
    CHECK(helpers.load(request(kData / "blocks.png")).failure == Failure::none);
    // A goodbye racing with a request: sent again to a new one (which says goodbye too here).
    isolate::Helpers leaving{fake("goodbye")};
    const picture::Loaded left = leaving.load(request(kData / "blocks.png"));
    CHECK(left.failure == Failure::unavailable);
    CHECK(leaving.running() == 0);
}

TEST_CASE("helpers: a helper that crashes, hangs or talks nonsense is let go of") {
    for (const char* mode : {"crash", "hang", "garbage", "big-lie", "too-wide", "unsealed"}) {
        INFO(mode);
        isolate::Helpers helpers{fake(mode)};
        const auto start = std::chrono::steady_clock::now();
        const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
        CHECK(loaded.failure == Failure::unavailable);
        CHECK(loaded.error() == "Preview unavailable");
        CHECK_FALSE(loaded.detail.empty());
        CHECK(loaded.image.empty());
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{2});
        CHECK(helpers.running() == 0);  // killed and waited for
    }
}

TEST_CASE("helpers: a helper's place is free once the process reading the file is gone too") {
    isolate::Helpers helpers{fake("linger")};
    const auto start = std::chrono::steady_clock::now();
    CHECK(helpers.load(request(kData / "blocks.png")).failure == Failure::unavailable);
    CHECK(std::chrono::steady_clock::now() - start > std::chrono::milliseconds{690});
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: a picture whose size wraps is refused before anything is copied") {
    // 2^31 x (2^31 + 2) pixels: 2^64 + 2^34 bytes, 16 GiB once wrapped, in a sparse memfd.
    for (const std::uint32_t side : {std::uint32_t{128}, std::uint32_t{0}}) {  // 0: any size
        INFO(side);
        isolate::Helpers helpers{fake("wrap")};
        const auto start = std::chrono::steady_clock::now();
        const picture::Loaded loaded = helpers.load(request(kData / "blocks.png", side));
        CHECK(loaded.failure == Failure::unavailable);
        CHECK(loaded.image.empty());
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{2});
        CHECK(helpers.running() == 0);
    }
}

TEST_CASE("helpers: large files take their turn, small ones never wait for them") {
    const TempDir dir;
    const fs::path large_a = dir.path / "a.jpg";
    const fs::path large_b = dir.path / "b.jpg";
    const fs::path small_a = dir.path / "c.jpg";
    const fs::path small_b = dir.path / "d.jpg";
    std::ofstream{large_a} << std::string(100, 'x');
    std::ofstream{large_b} << std::string(100, 'x');
    std::ofstream{small_a} << "x";
    std::ofstream{small_b} << "x";
    isolate::HelperOptions options = fake("slow");  // 300 ms a picture
    options.max_helpers = 4;
    options.timeout = std::chrono::seconds{5};
    options.large_file = 50;
    options.large_at_once = 1;
    isolate::Helpers helpers{options};
    // Two at once, timed: both made, and how long the pair took.
    const auto both = [&](const picture::LoadRequest& first, const picture::LoadRequest& second) {
        const auto start = std::chrono::steady_clock::now();
        auto one = std::async(std::launch::async, [&] { return helpers.load(first); });
        auto two = std::async(std::launch::async, [&] { return helpers.load(second); });
        CHECK(one.get().failure == Failure::none);
        CHECK(two.get().failure == Failure::none);
        return std::chrono::steady_clock::now() - start;
    };
    static_cast<void>(both(request(small_a), request(small_b)));  // two helpers started first
    constexpr auto one_picture = std::chrono::milliseconds{300};
    CHECK(both(request(large_a), request(large_b)) >= 2 * one_picture);  // one after the other
    CHECK(both(request(small_a), request(small_b)) < 2 * one_picture);   // side by side
    CHECK(both(request(large_a), request(small_a)) < 2 * one_picture);   // small: no wait
    picture::LoadRequest shown = request(large_b);
    shown.jumps_queue = true;
    CHECK(both(request(large_a), shown) < 2 * one_picture);  // the preview does not wait
}

TEST_CASE("helpers: a picture no longer wanted lets its helper go mid-work") {
    isolate::HelperOptions options = fake("hang");
    options.timeout = std::chrono::seconds{10};  // never reached: the stop comes first
    isolate::Helpers helpers{options};
    const auto start = std::chrono::steady_clock::now();
    picture::LoadRequest asked = request(kData / "blocks.png");
    asked.stopped = [start] {
        return std::chrono::steady_clock::now() - start > std::chrono::milliseconds{150};
    };
    const picture::Loaded loaded = helpers.load(asked);
    CHECK(loaded.failure == Failure::unavailable);
    CHECK(loaded.detail == "stopped");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{1});
    CHECK(helpers.running() == 0);  // killed and waited for

    // Stopped before it is asked: no helper is started for it.
    asked.stopped = [] { return true; };
    CHECK(helpers.load(asked).detail == "stopped");
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: a large file no longer wanted stops waiting for its turn") {
    const TempDir dir;
    const fs::path large_a = dir.path / "a.jpg";
    const fs::path large_b = dir.path / "b.jpg";
    std::ofstream{large_a} << std::string(100, 'x');
    std::ofstream{large_b} << std::string(100, 'x');
    isolate::HelperOptions options = fake("hang");
    options.timeout = std::chrono::seconds{10};
    options.large_file = 50;
    options.large_at_once = 1;
    isolate::Helpers helpers{options};
    const auto start = std::chrono::steady_clock::now();
    const auto after = [start](std::chrono::milliseconds wait) {
        return [start, wait] { return std::chrono::steady_clock::now() - start > wait; };
    };
    picture::LoadRequest holding = request(large_a);  // takes the turn and keeps it for 2 s
    holding.stopped = after(std::chrono::seconds{2});
    auto first = std::async(std::launch::async, [&] { return helpers.load(holding); });
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    picture::LoadRequest waiting = request(large_b);
    waiting.stopped = after(std::chrono::milliseconds{200});
    CHECK(helpers.load(waiting).detail == "stopped");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds{1500});  // no turn
    CHECK(first.get().detail == "stopped");
}

TEST_CASE("helpers: a helper without its cage never works, and Nordend says why") {
    isolate::Helpers helpers{fake("no-sandbox")};
    const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
    CHECK(loaded.failure == Failure::unavailable);
    CHECK(loaded.detail == "the preview helper could not set up its sandbox");
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: no helper, no picture, and nothing parsed here instead") {
    isolate::HelperOptions missing;
    missing.program = "/nonexistent/nordend-preview";
    isolate::Helpers helpers{missing};
    const picture::Loaded loaded = helpers.load(request(kData / "blocks.png"));
    CHECK(loaded.failure == Failure::unavailable);
    CHECK(loaded.image.empty());
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: only regular files are sent") {
    const TempDir dir;
    isolate::Helpers helpers{real(1)};
    const fs::path fifo = dir.path / "pipe.jpg";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    CHECK(helpers.load(request(fifo)).failure == Failure::unreadable);  // and returns at once
    CHECK(helpers.load(request(dir.path)).failure == Failure::unreadable);
    CHECK(helpers.load(request(dir.path / "missing.png")).failure == Failure::unreadable);
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: load_picture goes where the loader says") {
    auto helpers = std::make_shared<isolate::Helpers>(fake("crash"));
    picture::set_loader([helpers](const picture::LoadRequest& r) { return helpers->load(r); });
    CHECK(picture::load_picture(request(kData / "blocks.png")).failure == Failure::unavailable);
    // No loader: no picture, never made here instead.
    picture::set_loader({});
    CHECK(picture::load_picture(request(kData / "blocks.png")).failure == Failure::unavailable);
    // Back to what the other tests use: the image family in this process.
    picture::set_loader([](const picture::LoadRequest& r) { return image::load(r); });
    CHECK(picture::load_picture(request(kData / "blocks.png")).failure == Failure::none);
}

TEST_CASE("helpers: a picture goes to the engine that shows its type") {
    namespace engines = nordend::engines;

    const Back back;
    const auto engine = [](const char* name, const char* program, const char* type, bool info) {
        engines::Family family;
        family.name = "image";
        family.info = info;
        family.mime = {type};
        return engines::Engine{
            .manifest = {.name = name, .program = name, .families = {std::move(family)}},
            .program = program,
            .manifest_path = {}};
    };
    engines::Registry registry;
    REQUIRE(registry.add(engine("base", NORDEND_PREVIEW_HELPER, "image/png", true)));
    REQUIRE(registry.add(engine("second", NORDEND_FAKE_HELPER, "image/heic", false)));
    // Only the fake helper heeds the mode: it says every picture is 1x1, of a 6000x4000 one.
    isolate::HelperOptions options = fake("shown-ok");
    options.timeout = std::chrono::milliseconds{3000};
    isolate::use_engines(registry, options);

    const auto full_width = [](const char* mime) {
        picture::LoadRequest asked = request(kData / "blocks.png");
        asked.mime = mime;
        const picture::Loaded loaded = picture::load_picture(asked);
        CAPTURE(loaded.detail);
        CHECK(loaded.failure == Failure::none);
        return loaded.full_width;
    };
    const std::uint32_t real_width = image::load(request(kData / "blocks.png")).full_width;
    REQUIRE(real_width != 6000);
    CHECK(full_width("image/png") == real_width);
    CHECK(full_width("image/heic") == 6000);
    CHECK(full_width("image/png") == real_width);
    // A type no engine lists, or none: the first engine.
    CHECK(full_width("image/x-other") == real_width);
    CHECK(full_width("") == real_width);

    // The information too, and only from a family that gives it.
    CHECK(picture::load_photo_info(kData / "shot.jpg", "image/png").camera == "OM-1");
    CHECK(picture::load_photo_info(kData / "shot.jpg", "").camera == "OM-1");
    CHECK(picture::load_photo_info(kData / "shot.jpg", "image/heic").camera.empty());
}

TEST_CASE("helpers: an unknown picture falls back once to the other image engine") {
    namespace engines = nordend::engines;

    const Back back;
    const TempDir dir;
    dir.write("plain.heic", "not an image");
    const auto engine = [](const char* name, const char* program, const char* type, bool info) {
        engines::Family family;
        family.name = "image";
        family.info = info;
        family.thumbnails = true;
        family.mime = {type};
        return engines::Engine{
            .manifest = {.name = name, .program = name, .families = {std::move(family)}},
            .program = program,
            .manifest_path = {}};
    };

    engines::Registry registry;
    REQUIRE(registry.add(engine("base", NORDEND_PREVIEW_HELPER, "image/jpeg", true)));
    REQUIRE(registry.add(engine("second", NORDEND_FAKE_HELPER, "image/heif", true)));
    isolate::HelperOptions options = fake("unknown");
    options.timeout = std::chrono::milliseconds{3000};
    isolate::use_engines(registry, options);

    // JPEG named .heic: the second engine reports unknown_format, so base decodes it and its EXIF.
    auto wrong_ext = request(kData / "shot.jpg");
    wrong_ext.mime = "image/heif";
    CHECK(picture::load_picture(wrong_ext).failure == Failure::none);
    CHECK(picture::load_photo_info(kData / "shot.jpg", "image/heif").camera == "OM-1");

    // Both engines report unknown_format: keep the first engine's answer.
    auto unknown = request(dir.path / "plain.heic");
    unknown.mime = "image/heif";
    const picture::Loaded kept = picture::load_picture(unknown);
    CHECK(kept.failure == Failure::unknown_format);
    CHECK(kept.detail == "fake unknown");

    // Fonts do not fall back to another image engine.
    auto font = request(fs::path{NORDEND_TEST_DATA} / "font" / "test.ttf");
    font.font = true;
    font.mime = "image/heif";
    const picture::Loaded font_reply = picture::load_picture(font);
    CHECK(font_reply.failure == Failure::unknown_format);
    CHECK(font_reply.detail == "fake unknown");

    // Cancellation is checked between the first and second engine.
    int checks = 0;
    auto cancelled = request(kData / "shot.jpg");
    cancelled.mime = "image/heif";
    cancelled.stopped = [&checks] { return ++checks > 1; };
    const picture::Loaded stopped = picture::load_picture(cancelled);
    CHECK(stopped.failure == Failure::unavailable);
    CHECK(stopped.detail == "stopped");

    // At most one extra engine is asked when more than two exist.
    engines::Registry three;
    REQUIRE(three.add(engine("first", NORDEND_FAKE_HELPER, "image/heif", true)));
    REQUIRE(three.add(engine("second", NORDEND_FAKE_HELPER, "image/avif", true)));
    REQUIRE(three.add(engine("third", NORDEND_PREVIEW_HELPER, "image/png", true)));
    isolate::use_engines(three, options);
    CHECK(picture::load_picture(wrong_ext).failure == Failure::unknown_format);

    // A lone engine does not ask anyone else.
    engines::Registry single;
    REQUIRE(single.add(engine("base", NORDEND_PREVIEW_HELPER, "image/jpeg", true)));
    isolate::use_engines(single, options);
    unknown.mime = "image/jpeg";
    CHECK(picture::load_picture(unknown).failure == Failure::unknown_format);
}

#ifdef NORDEND_HEIF_HELPER
TEST_CASE("helpers: a photo with a wrong extension falls back between base and heif engines") {
    namespace engines = nordend::engines;

    const Back back;
    const engines::Registry registry =
        engines::Registry::load(NORDEND_ENGINES, [](std::string_view program) {
            return program == "nordend-preview" ? fs::path{NORDEND_PREVIEW_HELPER}
                                                : fs::path{NORDEND_HEIF_HELPER};
        });
    REQUIRE(registry.engines().size() == 2);
    isolate::use_engines(registry);

    const auto load_as = [](const fs::path& path, const char* mime) {
        picture::LoadRequest asked = request(path);
        asked.mime = mime;
        return picture::load_picture(asked);
    };
    CHECK(load_as(kData / "shot.jpg", "image/heif").failure == Failure::none);
    CHECK(load_as(kData / "blocks.png", "image/avif").failure == Failure::none);
    CHECK(load_as(kData / "blocks.avif", "image/jpeg").failure == Failure::none);
    const Failure direct_heic = load_as(kData / "shot.heic", "image/heif").failure;
    CHECK((direct_heic == Failure::none || direct_heic == Failure::no_hevc_decoder));
    CHECK(load_as(kData / "shot.heic", "image/jpeg").failure == direct_heic);
    CHECK(load_as(kData / "blocks.png", "image/png").failure == Failure::none);
    CHECK(load_as(kData / "blocks.avif", "image/avif").failure == Failure::none);

    CHECK(picture::load_photo_info(kData / "shot.jpg", "image/heif").camera == "OM-1");
    CHECK(picture::load_photo_info(kData / "shot.heic", "image/jpeg").camera == "OM-1");
    const picture::PhotoInfo avif_info =
        picture::load_photo_info(kData / "blocks.avif", "image/jpeg");
    CHECK(avif_info.width == 48);
    CHECK(avif_info.height == 32);

    const TempDir dir;
    dir.write("plain.jpg", "not an image");
    CHECK(load_as(dir.path / "plain.jpg", "image/jpeg").failure == Failure::unknown_format);
}
#endif

TEST_CASE("helpers: an engine runs no more helpers than its manifest allows") {
    namespace engines = nordend::engines;
    const Back back;
    engines::Registry registry;
    REQUIRE(registry.add(
        {.manifest = {.name = "one",
                      .program = "one",
                      .helpers = 1,
                      .families = {{.name = "f", .thumbnails = true, .mime = {"image/png"}}}},
         .program = NORDEND_FAKE_HELPER,
         .manifest_path = {}}));
    isolate::HelperOptions options = fake("slow");  // 300 ms a picture
    options.max_helpers = 4;
    options.timeout = std::chrono::seconds{5};
    isolate::use_engines(registry, options);
    const auto load = [] { return picture::load_picture(request(kData / "blocks.png")); };
    const auto start = std::chrono::steady_clock::now();
    auto other = std::async(std::launch::async, load);
    CHECK(load().failure == Failure::none);
    CHECK(other.get().failure == Failure::none);
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds{600});
}

TEST_CASE("helpers: a cancelled request stops waiting when every helper is busy") {
    isolate::HelperOptions options = fake("hang");
    options.max_helpers = 1;
    options.timeout = std::chrono::seconds{30};
    isolate::Helpers helpers{options};

    std::atomic<bool> stop_busy{false};
    std::atomic<bool> busy_done{false};
    picture::LoadRequest busy_request = request(kData / "blocks.png");
    busy_request.stopped = [&stop_busy] { return stop_busy.load(); };
    auto busy = std::async(std::launch::async, [&] {
        static_cast<void>(helpers.load(busy_request));
        busy_done.store(true);
    });
    while (helpers.running() < 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    // First check is at Helpers::load entry (passes to reach take()); the next runs inside take().
    std::atomic<int> checks{0};
    picture::LoadRequest waiting_request = request(kData / "blocks.png");
    waiting_request.stopped = [&checks] { return checks.fetch_add(1) >= 1; };
    auto waiting = std::async(std::launch::async, [&] { return helpers.load(waiting_request); });

    const std::future_status status = waiting.wait_for(std::chrono::seconds{5});
    const bool busy_still_running = !busy_done.load();
    stop_busy.store(true);
    busy.get();
    REQUIRE(status == std::future_status::ready);
    const picture::Loaded loaded = waiting.get();
    CHECK(busy_still_running);
    CHECK(checks.load() >= 2);
    CHECK(loaded.failure == Failure::unavailable);
    CHECK(loaded.detail == "stopped");
}

TEST_CASE("helpers: the helper reads the same text as this process") {
    const TempDir dir;
    const auto write = [&](const char* name, std::string_view bytes) {
        const fs::path path = dir.path / name;
        std::ofstream{path, std::ios::binary} << bytes;
        return path;
    };
    std::string many;
    for (int i = 0; i < 3000; ++i) {
        many += "line\t" + std::to_string(i) + (i % 2 == 0 ? "\r\n" : "\n");
    }
    const std::vector<fs::path> files{
        write("utf8.txt", "caffè ☕\n\tok\n"),
        write("latin1.txt", "caff\xE8 3\x80\n"),
        write("utf16.txt", std::string_view{"\xFF\xFEh\0i\0\n\0\xE8\0", 10}),
        write("binary.txt", std::string_view{"a\0b", 3}),
        write("empty.txt", ""),
        write("newline.txt", "\n"),
        write("many.txt", many),
        // Tabs grow the most: with tab_width 16, about 14 bytes for each one read.
        write("tabs.txt",
              [] {
                  std::string tabs;
                  for (int i = 0; i < 1000; ++i) {
                      tabs += "\t\t\t\t\t\t\t\n";
                  }
                  return tabs;
              }()),
        fs::path{NORDEND_TEST_DATA} / ".." / "text_test.cpp",
    };
    isolate::Helpers helpers{real(1)};
    for (const text::Limits limits :
         {text::Limits{}, text::Limits{.max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40},
          text::Limits{.max_bytes = 100, .max_line_bytes = 3, .max_lines = 0, .tab_width = 8},
          text::Limits{.max_bytes = 8192, .tail = true},
          text::Limits{
              .max_bytes = 4096, .max_line_bytes = 1024, .max_lines = 0, .tab_width = 16}}) {
        for (const fs::path& file : files) {
            INFO(file.filename().string(), " ", limits.max_bytes);
            const bool code = file.extension() == ".cpp";
            const text::LoadRequest request{
                .path = file, .mime = code ? "text/x-c++src" : "text/plain", .limits = limits};
            const text::Loaded there = helpers.load_text(request);
            const text::Loaded here = nordend::formats::text::load(request);
            CHECK(there.failure == here.failure);
            CHECK(there.detail == here.detail);
            CHECK(there.text.lines == here.text.lines);
            CHECK(there.text.truncated == here.text.truncated);
            CHECK(there.text.encoding == here.text.encoding);
            CHECK(there.text.crlf == here.text.crlf);
            CHECK(there.text.tail == here.text.tail);
            CHECK(there.text.language == here.text.language);
            CHECK(there.text.spans == here.text.spans);
            CHECK(there.text.language == (code ? "C++" : ""));
            CHECK(there.text.spans.empty() != code);
        }
    }
    CHECK(helpers.load_text({.path = files[2], .mime = {}, .limits = {}}).text.encoding ==
          text::Encoding::utf16le);
    CHECK(helpers.load_text({.path = files[3], .mime = {}, .limits = {}}).failure ==
          text::Failure::binary);
    CHECK(helpers.running() == 1);
    // Only regular files are sent.
    const fs::path fifo = dir.path / "pipe.txt";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    CHECK(helpers.load_text({.path = fifo, .mime = {}, .limits = {}}).failure ==
          text::Failure::unreadable);
    CHECK(helpers.load_text({.path = dir.path / "missing.txt", .mime = {}, .limits = {}}).failure ==
          text::Failure::unreadable);
}

TEST_CASE("helpers: a text request travels whole, and too much is refused") {
    namespace protocol = isolate::protocol;
    const std::vector<std::byte> bytes = protocol::encode_text_request(
        {.max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40, .tab_width = 8}, "notes.md",
        "text/markdown");
    const std::optional<protocol::TextAsk> ask = protocol::decode_text_request(bytes);
    REQUIRE(ask.has_value());
    const protocol::TextAsk back = ask.value_or(protocol::TextAsk{});
    CHECK(back.limits.max_bytes == 8192);
    CHECK(back.limits.max_line_bytes == 256);
    CHECK(back.limits.max_lines == 40);
    CHECK(back.limits.tab_width == 8);
    CHECK(back.name == "notes.md");
    CHECK(back.mime == "text/markdown");
    CHECK_FALSE(back.limits.tail);
    const std::optional<protocol::TextAsk> tail = protocol::decode_text_request(
        protocol::encode_text_request({.tail = true}, "app.log", "text/x-log"));
    CHECK(tail.value_or(protocol::TextAsk{}).limits.tail);
    // A tail that is neither 0 nor 1 is nonsense.
    std::vector<std::byte> two = bytes;
    two[offsetof(protocol::TextRequest, tail)] = std::byte{2};
    CHECK_FALSE(protocol::decode_text_request(two));
    // Names are cut at 255 bytes; limits past the helper's are lowered to them.
    const std::optional<protocol::TextAsk> long_name = protocol::decode_text_request(
        protocol::encode_text_request({.max_bytes = std::size_t{1} << 30U,
                                       .max_line_bytes = 1U << 20U,
                                       .max_lines = 0,
                                       .tab_width = 100},
                                      std::string(400, 'n'), "text/plain"));
    REQUIRE(long_name.has_value());
    CHECK(long_name.value_or(protocol::TextAsk{}).name.size() == 255);
    CHECK(long_name.value_or(protocol::TextAsk{}).limits.max_bytes == protocol::kMaxTextBytes);
    CHECK(long_name.value_or(protocol::TextAsk{}).limits.tab_width == protocol::kMaxTabWidth);
    // Nonsense: cut short, longer, zero limits.
    CHECK_FALSE(protocol::decode_text_request(std::span{bytes}.first(bytes.size() - 1)));
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    CHECK_FALSE(protocol::decode_text_request(longer));
    CHECK_FALSE(
        protocol::decode_text_request(protocol::encode_text_request({.max_bytes = 0}, "a", "b")));
    CHECK_FALSE(protocol::decode_text_request(
        protocol::encode_text_request({.max_line_bytes = 0}, "a", "b")));
    CHECK_FALSE(
        protocol::decode_text_request(protocol::encode_text_request({.tab_width = 0}, "a", "b")));
    CHECK_FALSE(protocol::decode_text_request({}));
}

TEST_CASE("helpers: a helper that lies about a text is let go of") {
    const TempDir dir;
    const fs::path file = dir.path / "a.txt";
    std::ofstream{file} << "a\nb\nc\n";
    // text-huge says 2^32 - 1 bytes and as many spans, text-sparse more bytes than the file read
    // can become: no room is made for them.
    for (const char* mode : {"crash", "garbage", "text-lie", "text-huge", "text-sparse"}) {
        INFO(mode);
        isolate::Helpers helpers{fake(mode)};
        const text::Loaded loaded = helpers.load_text({.path = file, .mime = {}, .limits = {}});
        CHECK(loaded.failure == text::Failure::unavailable);
        CHECK_FALSE(loaded.detail.empty());
        CHECK(loaded.text.lines.empty());
        CHECK(helpers.running() == 0);
    }
}

TEST_CASE("helpers: a text's payload travels whole, and spans out of place are refused") {
    namespace protocol = isolate::protocol;
    text::Text sent;
    sent.lines = {"int x;", "", "// é"};
    sent.spans = {{{.start = 0, .length = 3, .style = text::Style::type}},
                  {},
                  {{.start = 0, .length = 5, .style = text::Style::comment}}};
    std::uint32_t bytes = 0;
    std::uint32_t spans = 0;
    std::uint32_t headings = 0;
    const std::vector<std::byte> payload =
        protocol::encode_text_payload(sent, bytes, spans, headings);
    CHECK(bytes == 13);
    CHECK(spans == 2);
    CHECK(headings == 0);
    CHECK(payload.size() == 16 + (2 * 12));
    text::Text back;
    REQUIRE(protocol::decode_text_payload(payload, 3, bytes, spans, headings, true, {}, back));
    CHECK(back.lines == sent.lines);
    CHECK(back.spans == sent.spans);
    CHECK(back.headings.empty());
    // Without colours: no spans at all, not one empty list per line.
    text::Text plain;
    plain.lines = sent.lines;
    const std::vector<std::byte> plain_payload =
        protocol::encode_text_payload(plain, bytes, spans, headings);
    REQUIRE(protocol::decode_text_payload(plain_payload, 3, bytes, 0, 0, false, {}, back));
    CHECK(back.spans.empty());

    // A span changed in the payload: past its line, overlapping, out of order, an unknown style.
    const auto refused = [&](std::size_t number, std::uint32_t value) {
        std::vector<std::byte> changed = payload;
        std::memcpy(changed.data() + 16 + (number * 4), &value, sizeof(value));
        text::Text out;
        return !protocol::decode_text_payload(changed, 3, 13, 2, 0, true, {}, out);
    };
    CHECK(refused(0, 3));                // the first span on a line that is not there
    CHECK(refused(1, 4));                // starts at 4, 3 long: past "int x;"
    CHECK(refused(2, (7U << 8U) | 1U));  // 7 long
    CHECK(refused(2, (3U << 8U) | 8U));  // style 8
    CHECK(refused(2, 1U));               // 0 long
    CHECK(refused(3, 0));                // the second span over the first
    CHECK_FALSE(refused(1, 0));          // unchanged
    text::Text out;
    CHECK_FALSE(protocol::decode_text_payload(std::span{payload}.first(payload.size() - 1), 3, 13,
                                              2, 0, true, {}, out));
    CHECK_FALSE(protocol::decode_text_payload(payload, 2, 13, 2, 0, true, {}, out));  // lines
    CHECK_FALSE(
        protocol::decode_text_payload(payload, 3, 13, 2, 0, true, {.max_line_bytes = 5}, out));
    // No more bytes than the file read can become: 16 for each byte read at tab_width 16, and 4
    // at tab_width 2, since a byte can still become a character of 3 bytes in UTF-8.
    const text::Limits tabs{.max_bytes = 4096, .max_line_bytes = 1024, .tab_width = 16};
    CHECK(protocol::text_payload_fits(4097, 4097 * 16, 0, 0, tabs));
    CHECK_FALSE(protocol::text_payload_fits(4097, (4097 * 16) + 1, 0, 0, tabs));
    const text::Limits narrow{.max_bytes = 2048, .max_line_bytes = 1024, .tab_width = 2};
    CHECK(protocol::text_payload_fits(2049, 2049 * 4, 0, 0, narrow));
    CHECK_FALSE(protocol::text_payload_fits(2049, (2049 * 4) + 1, 0, 0, narrow));
    // The limits as the helper is given them: no line is longer than kMaxTextLineBytes.
    const text::Limits wide{.max_line_bytes = std::size_t{1} << 20};
    CHECK_FALSE(protocol::text_payload_fits(1, protocol::kMaxTextLineBytes + 2, 0, 0, wide));
    CHECK(protocol::text_payload_fits(1, 2, 0, 0,
                                      {.max_line_bytes = std::numeric_limits<std::size_t>::max()}));
    CHECK_FALSE(protocol::text_payload_fits(2, 2, 0, 3, {}));
    CHECK_FALSE(protocol::text_payload_fits(text::kMaxPlaceholderHeadings + 2, 0, 0,
                                            text::kMaxPlaceholderHeadings + 1, {}));

    // Placeholder headings: round-trip and validation of kind, number, line and ordering.
    text::Text doc;
    doc.extracted = true;
    doc.lines = {"", "First body", "", "", "Second body"};
    doc.spans.assign(doc.lines.size(), {});
    doc.headings = {{.line = 0, .kind = text::HeadingKind::slide, .number = 1},
                    {.line = 3, .kind = text::HeadingKind::sheet, .number = 42}};
    std::uint32_t doc_bytes = 0;
    std::uint32_t doc_spans = 0;
    std::uint32_t doc_headings = 0;
    const std::vector<std::byte> doc_payload =
        protocol::encode_text_payload(doc, doc_bytes, doc_spans, doc_headings);
    REQUIRE(doc_headings == 2);
    text::Text doc_back;
    REQUIRE(protocol::decode_text_payload(doc_payload, 5, doc_bytes, doc_spans, doc_headings, true,
                                          {}, doc_back));
    CHECK(doc_back.lines == doc.lines);
    CHECK(doc_back.headings == doc.headings);

    const std::size_t headings_offset = protocol::text_payload_size(doc_bytes, doc_spans, 0);
    const auto bad_heading = [&](std::size_t word_index, std::uint32_t value) {
        std::vector<std::byte> changed = doc_payload;
        std::memcpy(changed.data() + headings_offset + (word_index * 4), &value, sizeof(value));
        text::Text decoded;
        return !protocol::decode_text_payload(changed, 5, doc_bytes, doc_spans, doc_headings, true,
                                              {}, decoded);
    };
    CHECK(bad_heading(0, 1));                            // non-empty line ("First body")
    CHECK(bad_heading(0, 5));                            // past end of lines
    CHECK(bad_heading(1, 2));                            // unknown HeadingKind
    CHECK(bad_heading(1, 999));                          // unknown HeadingKind
    CHECK(bad_heading(2, 0));                            // number == 0
    CHECK(bad_heading(2, text::kMaxHeadingNumber + 1));  // number past cap
    CHECK(bad_heading(3, 0));                            // duplicate line (not strictly ascending)
    CHECK(bad_heading(3, 4));                            // non-empty line ("Second body")
    CHECK_FALSE(bad_heading(2, text::kMaxHeadingNumber));  // cap itself is accepted
    CHECK_FALSE(protocol::decode_text_payload(std::span{doc_payload}.first(doc_payload.size() - 1),
                                              5, doc_bytes, doc_spans, doc_headings, true, {},
                                              doc_back));
}

TEST_CASE("helpers: the helper lists and reads archives in its cage as this process does") {
    isolate::Helpers helpers{real(1)};
    const fs::path archives = fs::path{NORDEND_TEST_DATA} / "archive";
    for (const char* name :
         {"basic.zip", "aes.zip", "symlink.zip", "gnu.tar", "pax.tar.gz", "notes.txt.gz"}) {
        CAPTURE(name);
        const nordend::archive::Listing there = helpers.list_archive(archives / name, {});
        const int fd = ::open((archives / name).c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        const nordend::archive::Listing here = nordend::formats::archive::list(fd, {});
        CHECK(there.failure == here.failure);
        CHECK(there.format == here.format);
        CHECK(there.entries == here.entries);
        for (const nordend::archive::Entry& entry : there.entries) {
            CAPTURE(entry.path);
            const int out_there = ::memfd_create("there", MFD_CLOEXEC);
            const int out_here = ::memfd_create("here", MFD_CLOEXEC);
            const nordend::archive::Read read_there = helpers.read_archive_entry(
                archives / name, there.format, entry, out_there, 1 << 20);
            const nordend::archive::Read read_here =
                nordend::formats::archive::read_entry(fd, here.format, entry, out_here, 1 << 20);
            CHECK(read_there.failure == read_here.failure);
            CHECK(read_there.detail == read_here.detail);
            CHECK(read_there.bytes == read_here.bytes);
            struct stat a{};
            struct stat b{};
            REQUIRE(::fstat(out_there, &a) == 0);
            REQUIRE(::fstat(out_here, &b) == 0);
            CHECK(a.st_size == b.st_size);
            ::close(out_there);
            ::close(out_here);
        }
        ::close(fd);
    }
    // Not an archive: said, nothing else.
    const nordend::archive::Listing text = helpers.list_archive(kData / "blocks.png", {});
    CHECK(text.failure == nordend::archive::Failure::not_archive);
    CHECK(helpers.running() == 1);
}

TEST_CASE("helpers: a listing no longer wanted ends its helper") {
    isolate::HelperOptions options = fake("hang");
    options.timeout = std::chrono::seconds{10};  // never reached: the stop comes first
    isolate::Helpers helpers{options};
    const fs::path archive = fs::path{NORDEND_TEST_DATA} / "archive" / "pax.tar.gz";
    const auto start = std::chrono::steady_clock::now();
    const nordend::archive::Listing listing = helpers.list_archive(archive, {}, [start] {
        return std::chrono::steady_clock::now() - start > std::chrono::milliseconds{150};
    });
    CHECK(listing.failure == nordend::archive::Failure::unreadable);
    CHECK(listing.detail == "stopped");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{2});
    CHECK(helpers.running() == 0);
}

TEST_CASE("helpers: the process reading a file goes with its helper") {
    // A tar.gz of twelve files of 4 GiB of zeros: listing it takes seconds.
    std::string header(512, '\0');
    const auto put = [&header](std::size_t at, std::string_view field) {
        std::ranges::copy(field, header.begin() + static_cast<std::ptrdiff_t>(at));
    };
    put(0, "zeros");
    put(100, "0000644");
    put(124, "40000000000");
    put(148, "        ");
    put(156, "0");
    put(257, "ustar");
    put(263, "00");
    unsigned sum = 0;
    for (const char byte : header) {
        sum += static_cast<unsigned char>(byte);
    }
    put(148, std::format("{:06o}", sum));
    header[154] = '\0';
    const std::string zeros = gzipped(std::string(std::size_t{64} << 20, '\0'));
    const TempDir dir;
    {
        std::ofstream out{dir.path / "zeros.tar.gz", std::ios::binary};
        for (int i = 0; i < 12 * 65; ++i) {
            out << (i % 65 == 0 ? gzipped(header) : zeros);
        }
    }
    // Orphans come to this process, which can then see how they ended.
    REQUIRE(::prctl(PR_SET_CHILD_SUBREAPER, 1UL) == 0);
    isolate::Helpers helpers{real(1)};
    CHECK(helpers.load(request(kData / "blocks.png")).failure == Failure::none);  // it has started
    int asked = 0;  // every 100 ms: the listing is well under way
    const nordend::archive::Listing listing =
        helpers.list_archive(dir.path / "zeros.tar.gz", {}, [&asked] { return ++asked > 2; });
    CHECK(listing.detail == "stopped");
    CHECK(helpers.running() == 0);
    bool killed = false;
    for (int i = 0; i < 200 && !killed; ++i) {
        int status = 0;
        killed = ::waitpid(-1, &status, WNOHANG) > 0 && WIFSIGNALED(status) &&
                 WTERMSIG(status) == SIGKILL;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    CHECK(killed);
    ::prctl(PR_SET_CHILD_SUBREAPER, 0UL);
}

TEST_CASE("helpers: a sequence reads a tar.gz's entries in one helper, as this process does") {
    auto helpers = std::make_shared<isolate::Helpers>(real(2));
    const fs::path archive = fs::path{NORDEND_TEST_DATA} / "archive" / "pax.tar.gz";
    const nordend::archive::Listing listing = helpers->list_archive(archive, {});
    REQUIRE(listing.failure == nordend::archive::Failure::none);
    const int fd = ::open(archive.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    const auto bytes_of = [](int out) {
        std::string bytes;
        std::array<char, 4096> buffer{};
        off_t at = 0;
        ssize_t got = 0;
        while ((got = ::pread(out, buffer.data(), buffer.size(), at)) > 0) {
            bytes.append(buffer.data(), static_cast<std::size_t>(got));
            at += got;
        }
        return bytes;
    };
    {
        const std::unique_ptr<nordend::archive::EntrySequence> sequence =
            isolate::Helpers::open_sequence(helpers, archive, listing.format);
        std::size_t files = 0;
        for (const nordend::archive::Entry& entry : listing.entries) {
            if (entry.type != nordend::archive::Type::file) {
                continue;
            }
            CAPTURE(entry.path);
            ++files;
            const int out_there = ::memfd_create("there", MFD_CLOEXEC);
            const int out_here = ::memfd_create("here", MFD_CLOEXEC);
            const nordend::archive::Read there = sequence->read(entry, out_there, 1 << 20);
            const nordend::archive::Read here =
                nordend::formats::archive::read_entry(fd, listing.format, entry, out_here, 1 << 20);
            CHECK(there.failure == nordend::archive::Failure::none);
            CHECK(there.bytes == here.bytes);
            CHECK(bytes_of(out_there) == bytes_of(out_here));
            ::close(out_there);
            ::close(out_here);
        }
        CHECK(files >= 4);
        CHECK(helpers->running() == 1);  // one helper, taken for the whole sequence
    }
    ::close(fd);
    // Ended with the sequence, not given back: it held the files' descriptors.
    CHECK(helpers->running() == 0);
    CHECK(helpers->list_archive(archive, {}).failure == nordend::archive::Failure::none);
    CHECK(helpers->running() == 1);
}

TEST_CASE("helpers: an extracted file is checked as it is, not by the count its helper gave") {
    const TempDir dir;
    auto helpers = std::make_shared<isolate::Helpers>(fake("entry-long"));
    const nordend::fs::TransferResult result = extract_through(helpers, dir.path);
    // Each said its size and wrote more at once: none is left.
    CHECK(files_under(dir.path) == 0);
    CHECK(result.files_done == 0);
    CHECK(result.errors == std::vector<std::string>(4, "not the size the archive says, left out"));
}

TEST_CASE("helpers: an extracted file is checked again once its helper is gone") {
    const TempDir dir;
    auto helpers = std::make_shared<isolate::Helpers>(fake("entry-later"));
    const nordend::fs::TransferResult result = extract_through(helpers, dir.path);
    CHECK(helpers->running() == 0);  // ended with the sequence
    // Each file grew at the next request, through the copy of its descriptor the helper kept;
    // the last one was never written to again.
    CHECK(files_under(dir.path) == 1);
    CHECK(result.files_done == 1);
    CHECK(result.errors == std::vector<std::string>(3, "not the size the archive says, left out"));
}

TEST_CASE("helpers: one entry read for Quick Look ends its helper, then is checked") {
    const fs::path archive = fs::path{NORDEND_TEST_DATA} / "archive" / "gnu.tar";
    const int fd = ::open(archive.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    const nordend::archive::Listing listing = nordend::formats::archive::list(fd, {});
    ::close(fd);
    const auto file = std::ranges::find_if(listing.entries, [](const auto& entry) {
        return entry.type == nordend::archive::Type::file && entry.size > 0;
    });
    REQUIRE(file != listing.entries.end());
    const auto size_of = [](int out) {
        struct stat info{};
        REQUIRE(::fstat(out, &info) == 0);
        return static_cast<std::uint64_t>(info.st_size);
    };

    // More written than said: refused.
    isolate::Helpers long_one{fake("entry-long")};
    const int out = ::memfd_create("out", MFD_CLOEXEC);
    const nordend::archive::Read refused =
        long_one.read_archive_entry(archive, listing.format, *file, out, 1 << 20);
    CHECK(refused.failure == nordend::archive::Failure::unreadable);
    CHECK(refused.detail == "not the size the archive says");
    CHECK(long_one.running() == 0);
    ::close(out);

    // A copy of the descriptor kept for later: the helper is gone before the next read, so the
    // first entry stays as it was checked.
    isolate::Helpers later{fake("entry-later")};
    const int first = ::memfd_create("first", MFD_CLOEXEC);
    const int second = ::memfd_create("second", MFD_CLOEXEC);
    CHECK(later.read_archive_entry(archive, listing.format, *file, first, 1 << 20).failure ==
          nordend::archive::Failure::none);
    CHECK(later.running() == 0);
    CHECK(later.read_archive_entry(archive, listing.format, *file, second, 1 << 20).failure ==
          nordend::archive::Failure::none);
    CHECK(size_of(first) == file->size);
    ::close(first);
    ::close(second);
}

TEST_CASE("helpers: a sequence's read is stopped mid-entry, the helper with it") {
    // 4 GiB of zeros once inflated: one 64 MiB gzip member, 64 times over (gzip allows that).
    const std::string member = gzipped(std::string(std::size_t{64} << 20, '\0'));
    const TempDir dir;
    {
        std::ofstream out{dir.path / "zeros.gz", std::ios::binary};
        for (int i = 0; i < 64; ++i) {
            out.write(member.data(), static_cast<std::streamsize>(member.size()));
        }
    }
    auto helpers = std::make_shared<isolate::Helpers>(real(1));
    const nordend::archive::Listing listing = helpers->list_archive(dir.path / "zeros.gz", {});
    REQUIRE(listing.format == nordend::archive::Format::gzip);
    REQUIRE(listing.entries.size() == 1);
    // Into a pipe nobody reads: the helper fills it and waits, so the entry cannot end before
    // the stop, however fast zlib is. Stopped once the first bytes are there.
    std::array<int, 2> ends{};
    REQUIRE(::pipe2(ends.data(), O_CLOEXEC) == 0);
    const std::unique_ptr<nordend::archive::EntrySequence> sequence =
        isolate::Helpers::open_sequence(helpers, dir.path / "zeros.gz", listing.format, [&ends] {
            pollfd written{.fd = ends[0], .events = POLLIN, .revents = 0};
            return ::poll(&written, 1, 0) == 1;
        });
    const auto started = std::chrono::steady_clock::now();
    const nordend::archive::Read read =
        sequence->read(listing.entries.front(), ends[1], UINT64_MAX);
    const auto took = std::chrono::steady_clock::now() - started;
    ::close(ends[0]);
    ::close(ends[1]);
    CHECK(read.failure == nordend::archive::Failure::unreadable);
    CHECK(read.detail == "stopped");
    CHECK(took < std::chrono::seconds{2});  // seen at the next look at stopped
    CHECK(helpers->running() == 0);         // stopped: let go of, not given back
}

TEST_CASE("helpers: an archive's entries travel whole, and nonsense is refused") {
    namespace protocol = nordend::isolate::protocol;
    std::vector<nordend::archive::Entry> entries(3);
    entries[0].path = "docs/";
    entries[0].type = nordend::archive::Type::directory;
    entries[1].path = "docs/a.txt";
    entries[1].size = 13;
    entries[1].packed = 9;
    entries[1].mode = 0644;
    entries[1].mtime = 1794744000;
    entries[1].locator = 1234;
    entries[2].path = "link";
    entries[2].link = "docs/a.txt";
    entries[2].type = nordend::archive::Type::symlink;
    entries[2].unreadable = nordend::archive::Unreadable::encrypted;
    const std::vector<std::byte> payload = protocol::encode_archive_payload(entries);
    CHECK(payload.size() % 8 == 0);
    const auto back = protocol::decode_archive_payload(payload, 3, {});
    REQUIRE(back.has_value());
    CHECK(back.value_or(std::vector<nordend::archive::Entry>{}) == entries);

    CHECK_FALSE(protocol::decode_archive_payload(payload, 2, {}).has_value());  // bytes left over
    CHECK_FALSE(protocol::decode_archive_payload(payload, 4, {}).has_value());  // too few
    CHECK_FALSE(
        protocol::decode_archive_payload(std::span{payload}.first(payload.size() - 8), 3, {})
            .has_value());
    CHECK_FALSE(
        protocol::decode_archive_payload(payload, 3, {.max_entries = 2, .max_path_bytes = 4096})
            .has_value());
    CHECK_FALSE(
        protocol::decode_archive_payload(payload, 3, {.max_entries = 10, .max_path_bytes = 5})
            .has_value());
    std::vector<std::byte> wrong = payload;
    wrong[0] = std::byte{9};  // no such type
    CHECK_FALSE(protocol::decode_archive_payload(wrong, 3, {}).has_value());

    nordend::archive::Format format{};
    const protocol::ArchiveReadRequest request =
        protocol::encode_archive_read(nordend::archive::Format::tar_gzip, entries[1], 4096);
    const auto entry = protocol::decode_archive_read(request, format);
    REQUIRE(entry.has_value());
    CHECK(format == nordend::archive::Format::tar_gzip);
    CHECK(entry.value_or(nordend::archive::Entry{}).locator == 1234);
    CHECK(entry.value_or(nordend::archive::Entry{}).size == 13);
    protocol::ArchiveReadRequest bad = request;
    bad.format = 7;
    CHECK_FALSE(protocol::decode_archive_read(bad, format).has_value());
}
