#include "nordend/formats/image/load.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/picture/load.hpp"
#include "nordend/thumbs/cache.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace image = nordend::formats::image;
namespace picture = nordend::picture;
namespace thumbs = nordend::thumbs;
using nordend::test::TempDir;
using picture::Failure;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

void write_bytes(const fs::path& path, std::string_view bytes) {
    std::ofstream out{path, std::ios::binary};
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

picture::Loaded load(const fs::path& path, std::uint32_t side) {
    return image::load({.path = path, .max_width = side, .max_height = side});
}

}  // namespace

TEST_CASE("load: every format through the one path, the same for thumbnails") {
    const TempDir dir;
    write_bytes(dir.path / "blocks.ppm", std::string{"P6\n2 1\n255\n\xff\x00\x00\x00\x80\xff", 17});
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};
    for (const fs::path& file :
         {kData / "blocks.png", kData / "blocks.jpg", kData / "blocks.gif", kData / "blocks.webp",
          kData / "blocks.jxl", kData / "blocks-orient6.jpg", kData / "shot.jpg",
          kData / "with-thumbnail.jpg", kData / "tiff-preview.tif", dir.path / "blocks.ppm"}) {
        INFO(file.filename().string());
        const picture::Loaded loaded = load(file, 128);
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.error().empty());
        CHECK_FALSE(loaded.image.empty());
        CHECK(loaded.image.width <= 128);
        CHECK(loaded.image.height <= 128);
        const thumbs::Thumbnail thumbnail = cache.make(file, thumbs::Size::normal);
        REQUIRE(thumbnail.source != thumbs::Source::failed);
        CHECK(thumbnail.image.rgba == loaded.image.rgba);
        CHECK((thumbnail.source == thumbs::Source::preview) == loaded.from_preview);
    }
    // A plain TIFF (here one reduced-resolution image only) is decoded by Nordend's own TIFF
    // reader, not taken as a camera's preview.
    CHECK_FALSE(load(kData / "tiff-preview.tif", 1024).from_preview);
    // Turned upright, and the full size says so.
    const picture::Loaded turned = load(kData / "blocks-orient6.jpg", 1024);
    CHECK(turned.full_width == 32);
    CHECK(turned.full_height == 48);
    CHECK(turned.image.width == 32);
}

TEST_CASE("load: the bytes decide, not the name") {
    const TempDir dir;
    fs::copy_file(kData / "blocks.png", dir.path / "really a png.jpg");
    fs::copy_file(kData / "blocks.jpg", dir.path / "really a jpeg.png");
    fs::copy_file(kData / "blocks.webp", dir.path / "really a webp.orf");
    for (const char* name : {"really a png.jpg", "really a jpeg.png", "really a webp.orf"}) {
        INFO(name);
        const picture::Loaded loaded = load(dir.path / name, 64);
        CHECK(loaded.failure == Failure::none);
        CHECK(loaded.image.width == 48);
    }
}

TEST_CASE("load: each failure has its own plain reason") {
    const TempDir dir;
    write_bytes(dir.path / "empty.orf", "");
    write_bytes(dir.path / "noise.orf", "not a photo at all, just some words in a file");
    write_bytes(dir.path / "huge.ppm", "P6\n20000 20000\n255\n");
    write_bytes(dir.path / "fake.x3f", std::string{"FOVb\0\0\x04\0", 8});
    fs::copy_file(kData / "truncated.jpg", dir.path / "truncated.jpg");
    CHECK(load(dir.path / "empty.orf", 128).failure == Failure::damaged);
    CHECK(load(dir.path / "noise.orf", 128).failure == Failure::unknown_format);
    CHECK(load(dir.path / "huge.ppm", 128).failure == Failure::too_large);
    CHECK(load(dir.path / "truncated.jpg", 128).failure == Failure::damaged);
    CHECK(load(dir.path / "missing.jpg", 128).failure == Failure::unreadable);
    const picture::Loaded x3f = load(dir.path / "fake.x3f", 128);
    CHECK(x3f.failure == Failure::no_readable_preview);
    CHECK(x3f.error() == "No preview Nordend can show in this file");
    CHECK_FALSE(x3f.detail.empty());  // the technical reason, for the log
    // One sentence each, all different; none has none.
    std::set<std::string_view> sentences;
    for (const Failure failure : {Failure::unknown_format, Failure::no_readable_preview,
                                  Failure::too_large, Failure::damaged, Failure::unreadable}) {
        CHECK_FALSE(picture::failure_message(failure).empty());
        sentences.insert(picture::failure_message(failure));
    }
    CHECK(sentences.size() == 5);
    CHECK(picture::failure_message(Failure::none).empty());
}

TEST_CASE("load: exiv2 only for files that can carry a stored preview") {
    const TempDir dir;
    write_bytes(dir.path / "a.ppm", std::string{"P5 1 1 255 "} + "\x80");
    const std::uint64_t before = image::embedded_preview_reads();
    for (const fs::path& file : {kData / "blocks.png", kData / "blocks.gif", kData / "blocks.webp",
                                 kData / "blocks.jxl", kData / "blocks.jpg", dir.path / "a.ppm"}) {
        INFO(file.filename().string());
        CHECK(load(file, 128).failure == Failure::none);
    }
    CHECK(image::embedded_preview_reads() == before);               // a JPEG without EXIF included
    CHECK(load(kData / "shot.jpg", 128).failure == Failure::none);  // a camera's JPEG
    CHECK(load(kData / "tiff-preview.tif", 128).failure == Failure::none);  // a plain TIFF: ours
    CHECK(image::embedded_preview_reads() == before + 1);
}

TEST_CASE("load: raw files report their largest preview in shown_width and shown_height") {
    const auto read_file = [](const fs::path& path) {
        std::ifstream in{path, std::ios::binary};
        return std::vector<std::uint8_t>{std::istreambuf_iterator<char>{in},
                                         std::istreambuf_iterator<char>{}};
    };
    const auto write_raw = [](const fs::path& path, std::uint32_t full_w, std::uint32_t full_h,
                              std::uint16_t orientation, const std::vector<std::uint8_t>& small_jpg,
                              const std::vector<std::uint8_t>& large_jpg) {
        std::vector<std::uint8_t> out{'I', 'I', 'R', 'O', 8, 0, 0, 0};
        const auto put16 = [&out](std::uint16_t v) {
            out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
            out.push_back(static_cast<std::uint8_t>(v >> 8U));
        };
        const auto put32 = [&out](std::uint32_t v) {
            out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
            out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
            out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
            out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
        };
        const auto entry = [&](std::uint16_t tag, std::uint16_t type, std::uint32_t count,
                               std::uint32_t value) {
            put16(tag);
            put16(type);
            put32(count);
            put32(value);
        };
        // IFD0 at 8 (4 entries: 54 bytes), SubIFD offsets at 62 (8 bytes), SubIFD0 at 70
        // (30 bytes), SubIFD1 at 100 (30 bytes), JPEGs from 130.
        put16(4);
        entry(0x0100, 4, 1, full_w);
        entry(0x0101, 4, 1, full_h);
        entry(0x0112, 3, 1, orientation);
        entry(0x014A, 4, 2, 62);
        put32(0);
        put32(70);
        put32(100);
        const auto small_len = static_cast<std::uint32_t>(small_jpg.size());
        const auto large_len = static_cast<std::uint32_t>(large_jpg.size());
        put16(2);
        entry(0x0201, 4, 1, 130);
        entry(0x0202, 4, 1, small_len);
        put32(0);
        put16(2);
        entry(0x0201, 4, 1, 130 + small_len);
        entry(0x0202, 4, 1, large_len);
        put32(0);
        out.insert(out.end(), small_jpg.begin(), small_jpg.end());
        out.insert(out.end(), large_jpg.begin(), large_jpg.end());
        std::ofstream file{path, std::ios::binary};
        file.write(reinterpret_cast<const char*>(out.data()),  // NOLINT: bytes to chars
                   static_cast<std::streamsize>(out.size()));
    };

    const std::vector<std::uint8_t> small_jpg = read_file(kData / "blocks.jpg");          // 48x32
    const std::vector<std::uint8_t> large_jpg = read_file(kData / "with-thumbnail.jpg");  // 480x320
    const TempDir dir;
    const fs::path raw = dir.path / "sample.orf";
    const fs::path rotated = dir.path / "rotated.orf";
    write_raw(raw, 4000, 3000, 1, small_jpg, large_jpg);
    write_raw(rotated, 4000, 3000, 6, small_jpg, large_jpg);

    // Thumbnail request picks the 48x32 preview, yet reports the 480x320 largest preview in shown.
    const picture::Loaded thumb = load(raw, 48);
    REQUIRE(thumb.failure == Failure::none);
    CHECK(thumb.from_preview);
    CHECK(thumb.image.width == 48);
    CHECK(thumb.image.height == 32);
    CHECK(thumb.full_width == 4000);
    CHECK(thumb.full_height == 3000);
    CHECK(thumb.shown_width == 480);
    CHECK(thumb.shown_height == 320);

    // Quick Look request decodes the largest preview (480x320), matching shown.
    const picture::Loaded sharp = load(raw, 2560);
    REQUIRE(sharp.failure == Failure::none);
    CHECK(sharp.from_preview);
    CHECK(sharp.image.width == 480);
    CHECK(sharp.image.height == 320);
    CHECK(sharp.full_width == 4000);
    CHECK(sharp.full_height == 3000);
    CHECK(sharp.shown_width == 480);
    CHECK(sharp.shown_height == 320);

    // Orientation 6 swaps both full and shown to upright dimensions.
    const picture::Loaded rot_thumb = load(rotated, 48);
    REQUIRE(rot_thumb.failure == Failure::none);
    CHECK(rot_thumb.full_width == 3000);
    CHECK(rot_thumb.full_height == 4000);
    CHECK(rot_thumb.shown_width == 320);
    CHECK(rot_thumb.shown_height == 480);

    // Plain images and camera JPEGs (even when thumbnailed from EXIF) report shown == full.
    const picture::Loaded png = load(kData / "blocks.png", 128);
    CHECK(png.full_width == 48);
    CHECK(png.full_height == 32);
    CHECK(png.shown_width == 48);
    CHECK(png.shown_height == 32);

    const picture::Loaded cam_jpg = load(kData / "with-thumbnail.jpg", 128);
    REQUIRE(cam_jpg.failure == Failure::none);
    CHECK(cam_jpg.from_preview);
    CHECK(cam_jpg.full_width == 320);
    CHECK(cam_jpg.full_height == 480);
    CHECK(cam_jpg.shown_width == 320);
    CHECK(cam_jpg.shown_height == 480);

    // Incomplete full pair (4000x0) normalizes to 0x0 without corrupting valid shown dimensions.
    const fs::path half_full = dir.path / "half_full.orf";
    write_raw(half_full, 4000, 0, 1, small_jpg, large_jpg);
    const picture::Loaded half = load(half_full, 48);
    REQUIRE(half.failure == Failure::none);
    CHECK(half.full_width == 0);
    CHECK(half.full_height == 0);
    CHECK(half.shown_width == 480);
    CHECK(half.shown_height == 320);

    // A JPEG preview with SOF0 height == 0 (incomplete pair) does not count as the largest one.
    std::vector<std::uint8_t> zero_height_jpg = large_jpg;
    bool patched = false;
    for (std::size_t i = 2; i + 4 <= zero_height_jpg.size();) {
        if (zero_height_jpg[i] != 0xFF) {
            break;
        }
        const std::uint8_t marker = zero_height_jpg[i + 1];
        if (marker == 0xDA) {
            break;
        }
        const std::size_t len =
            (std::size_t{zero_height_jpg[i + 2]} << 8U) | zero_height_jpg[i + 3];
        if (len < 2) {
            break;
        }
        if (marker == 0xC0 && i + 7 < zero_height_jpg.size()) {
            zero_height_jpg[i + 5] = 0;
            zero_height_jpg[i + 6] = 0;
            patched = true;
            break;
        }
        i += 2 + len;
    }
    REQUIRE(patched);
    const fs::path bad_preview = dir.path / "zero_height_preview.orf";
    write_raw(bad_preview, 4000, 3000, 1, small_jpg, zero_height_jpg);
    const picture::Loaded valid_only = load(bad_preview, 48);
    REQUIRE(valid_only.failure == Failure::none);
    CHECK(valid_only.full_width == 4000);
    CHECK(valid_only.full_height == 3000);
    CHECK(valid_only.shown_width == 48);
    CHECK(valid_only.shown_height == 32);
}
