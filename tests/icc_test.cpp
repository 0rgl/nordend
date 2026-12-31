#include "icc.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "jpeg_segments.hpp"
#include "nordend/formats/image/decode.hpp"
#include "nordend/formats/image/load.hpp"
#include "nordend/picture/image.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace detail = nordend::formats::image::detail;
namespace image = nordend::formats::image;
namespace picture = nordend::picture;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Pixel = std::array<int, 4>;

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

Bytes bytes_of(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

void put32(Bytes& to, std::uint32_t value) {
    for (const unsigned shift : {24U, 16U, 8U, 0U}) {
        to.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void put(Bytes& to, std::string_view text) { to.insert(to.end(), text.begin(), text.end()); }

void put_fixed(Bytes& to, double value) {
    put32(to, static_cast<std::uint32_t>(static_cast<std::int32_t>(value * 65536.0)));
}

// A profile of three primaries (XYZ, D50) and one curve for them all.
Bytes profile_of(const std::array<std::array<double, 3>, 3>& primaries, const Bytes& curve) {
    Bytes data;
    Bytes table;
    const auto tag = [&](std::string_view name, const Bytes& value) {
        put(table, name);
        put32(table, static_cast<std::uint32_t>(128 + 4 + (6 * 12) + data.size()));
        put32(table, static_cast<std::uint32_t>(value.size()));
        data.insert(data.end(), value.begin(), value.end());
    };
    constexpr std::array<std::string_view, 3> kXyz{"rXYZ", "gXYZ", "bXYZ"};
    constexpr std::array<std::string_view, 3> kTrc{"rTRC", "gTRC", "bTRC"};
    for (std::size_t c = 0; c < 3; ++c) {
        Bytes xyz;
        put(xyz, std::string_view{"XYZ \0\0\0\0", 8});
        for (const double value : primaries.at(c)) {
            put_fixed(xyz, value);
        }
        tag(kXyz.at(c), xyz);
        tag(kTrc.at(c), curve);
    }
    Bytes out(128, 0);
    const auto write = [&](std::size_t at, std::string_view text) {
        std::copy(text.begin(), text.end(), out.begin() + static_cast<std::ptrdiff_t>(at));
    };
    write(12, "mntrRGB XYZ ");
    write(36, "acsp");
    put32(out, 6);
    out.insert(out.end(), table.begin(), table.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

Bytes gamma(std::uint16_t eight_eight) {
    Bytes curve;
    put(curve, std::string_view{"curv\0\0\0\0\0\0\0\x01", 12});
    curve.push_back(static_cast<std::uint8_t>(eight_eight >> 8U));
    curve.push_back(static_cast<std::uint8_t>(eight_eight));
    return curve;
}

constexpr std::array<std::array<double, 3>, 3> kAdobe{
    {{0.60974, 0.31111, 0.01947}, {0.20528, 0.62567, 0.06087}, {0.14919, 0.06322, 0.74457}}};

Pixel shown(const Bytes& profile, const std::array<std::uint8_t, 4>& pixel) {
    picture::Image one{.width = 1, .height = 1, .rgba = {pixel.begin(), pixel.end()}};
    detail::to_srgb(one, profile);
    return {one.rgba[0], one.rgba[1], one.rgba[2], one.rgba[3]};
}

bool near(const Pixel& a, const Pixel& b, int most) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a.at(i) - b.at(i)) > most) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE("icc: Display P3 and Adobe RGB, turned to sRGB") {
    const Bytes p3 = bytes_of(kData / "p3.icc");
    // sRGB's red, green and blue, as Display P3 writes them.
    CHECK(near(shown(p3, {234, 51, 35, 255}), {255, 0, 0, 255}, 2));
    CHECK(near(shown(p3, {117, 251, 76, 255}), {0, 255, 0, 255}, 3));
    CHECK(near(shown(p3, {0, 0, 245, 255}), {0, 0, 255, 255}, 2));
    // More than sRGB has: its edge.
    CHECK(near(shown(p3, {255, 0, 0, 255}), {255, 0, 0, 255}, 0));
    // Its red, and its middle green, in Adobe RGB (gamma 2.2).
    const Bytes adobe = profile_of(kAdobe, gamma(0x0233));
    CHECK(near(shown(adobe, {219, 0, 0, 255}), {255, 0, 0, 255}, 2));
    CHECK(near(shown(adobe, {144, 255, 60, 255}), {0, 255, 0, 255}, 3));
}

TEST_CASE("icc: greys stay grey, and the alpha is kept") {
    const Bytes p3 = bytes_of(kData / "p3.icc");
    for (int value = 0; value < 256; ++value) {
        const auto v = static_cast<std::uint8_t>(value);
        CHECK(near(shown(p3, {v, v, v, 7}), {value, value, value, 7}, 0));
    }
}

TEST_CASE("icc: the pixels stay as they are for sRGB, and for what is not read") {
    constexpr std::array<std::uint8_t, 4> kPixel{200, 30, 90, 255};
    constexpr Pixel kSame{200, 30, 90, 255};
    // sRGB's own primaries, its curve as "para" says it.
    constexpr std::array<std::array<double, 3>, 3> kSrgb{
        {{0.43607, 0.22249, 0.01392}, {0.38515, 0.71687, 0.09708}, {0.14307, 0.06061, 0.7141}}};
    Bytes curve;
    put(curve, std::string_view{"para\0\0\0\0\0\x03\0\0", 12});
    for (const double value : {2.4, 1 / 1.055, 0.055 / 1.055, 1 / 12.92, 0.04045}) {
        put_fixed(curve, value);
    }
    CHECK(shown(profile_of(kSrgb, curve), kPixel) == kSame);
    CHECK(shown({}, kPixel) == kSame);
    Bytes cmyk = bytes_of(kData / "p3.icc");
    std::copy_n("CMYK", 4, cmyk.begin() + 16);
    CHECK(shown(cmyk, kPixel) == kSame);
    // No white: every primary black.
    CHECK(shown(profile_of({}, curve), kPixel) == kSame);
}

TEST_CASE("icc: a broken profile changes nothing, wherever it is cut or wrong") {
    const Bytes whole = bytes_of(kData / "p3.icc");
    REQUIRE(whole.size() > 132);
    constexpr std::array<std::uint8_t, 4> kPixel{200, 30, 90, 255};
    constexpr Pixel kSame{200, 30, 90, 255};
    for (std::size_t length = 0; length < whole.size(); ++length) {
        const Bytes cut{whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(length)};
        CHECK(shown(cut, kPixel) == kSame);
    }
    // Any byte wrong: some colour or other, never a crash.
    for (std::size_t at = 0; at < whole.size(); ++at) {
        Bytes wrong = whole;
        wrong[at] = 0xFF;
        CHECK(shown(wrong, kPixel)[3] == 255);
    }
}

TEST_CASE("icc: every format's profile is used") {
    for (const char* name : {"p3.png", "p3.jpg", "p3.webp", "p3.jxl", "p3.tif"}) {
        CAPTURE(name);
        const picture::Loaded loaded =
            image::load({.path = kData / name, .max_width = 16, .max_height = 16});
        REQUIRE_MESSAGE(loaded.failure == picture::Failure::none, loaded.detail);
        const Bytes& rgba = loaded.image.rgba;
        REQUIRE(rgba.size() == std::size_t{16} * 16 * 4);
        CHECK(near({rgba[0], rgba[1], rgba[2], rgba[3]}, {255, 0, 0, 255}, 4));
    }
}

TEST_CASE("icc: a JPEG's own small preview has the photo's colours") {
    const picture::Loaded loaded =
        image::load({.path = kData / "p3-thumbnail.jpg", .max_width = 128, .max_height = 128});
    REQUIRE_MESSAGE(loaded.failure == picture::Failure::none, loaded.detail);
    CHECK(loaded.from_preview);
    const Bytes& rgba = loaded.image.rgba;
    REQUIRE(rgba.size() >= 4);
    CHECK(near({rgba[0], rgba[1], rgba[2], rgba[3]}, {255, 0, 0, 255}, 4));
}

TEST_CASE("icc: a JPEG's small preview has the photo's colours, however far the profile is") {
    const Bytes jpeg = bytes_of(kData / "p3-thumbnail.jpg");
    CHECK(detail::has_every_segment(jpeg));
    CHECK_FALSE(detail::has_every_segment(std::span{jpeg}.first(1000)));
    // A comment before the profile, which pushes it out of the first 64 kB.
    constexpr std::string_view kName = "ICC_PROFILE";
    const auto name = std::ranges::search(jpeg, kName).begin();
    REQUIRE(name != jpeg.end());
    Bytes comment(2 + 0xFFFF, 'x');
    std::ranges::copy(std::array<std::uint8_t, 4>{0xFF, 0xFE, 0xFF, 0xFF}, comment.begin());
    Bytes far{jpeg.begin(), name - 4};
    far.insert(far.end(), comment.begin(), comment.end());
    far.insert(far.end(), name - 4, jpeg.end());
    const nordend::test::TempDir dir;
    dir.write("far.jpg", std::string{far.begin(), far.end()});
    const picture::Loaded loaded =
        image::load({.path = dir.path / "far.jpg", .max_width = 128, .max_height = 128});
    REQUIRE_MESSAGE(loaded.failure == picture::Failure::none, loaded.detail);
    CHECK(loaded.from_preview);
    const Bytes& rgba = loaded.image.rgba;
    REQUIRE(rgba.size() >= 4);
    CHECK(near({rgba[0], rgba[1], rgba[2], rgba[3]}, {255, 0, 0, 255}, 4));
}

TEST_CASE("icc: a profile larger than any is not copied out of a JPEG or a WebP") {
    // Segments of 60000 bytes each: 17 are within kMaxIcc, 18 are not.
    const auto jpeg = [](std::uint8_t count) {
        Bytes out{0xFF, 0xD8};
        for (std::uint8_t number = 1; number <= count; ++number) {
            constexpr std::size_t kLength = 2 + 14 + 60000;
            out.insert(out.end(), {0xFF, 0xE2, kLength >> 8U, kLength & 0xFFU});
            put(out, std::string_view{"ICC_PROFILE\0", 12});
            out.insert(out.end(), {number, count});
            out.resize(out.size() + 60000, number);
        }
        return out;
    };
    CHECK(detail::jpeg_icc(jpeg(17)).size() == std::size_t{17} * 60000);
    CHECK(detail::jpeg_icc(jpeg(18)).empty());

    const Bytes webp = bytes_of(kData / "p3.webp");
    CHECK_FALSE(image::decode(webp).icc.empty());
    const auto chunk = std::ranges::search(webp, std::string_view{"ICCP"}).begin();
    REQUIRE(chunk != webp.end());
    // The same with zeros after the profile, up to two bytes more than kMaxIcc.
    const std::size_t before = chunk[4] | (std::size_t{chunk[5]} << 8U);
    REQUIRE(before % 2 == 0);
    const auto rest = chunk + 8 + static_cast<std::ptrdiff_t>(before);
    Bytes large{webp.begin(), rest};
    large.resize(large.size() + detail::kMaxIcc + 2 - before, 0);
    large.insert(large.end(), rest, webp.end());
    const auto put_size = [&large](std::size_t at, std::size_t size) {  // little-endian
        for (const unsigned shift : {0U, 8U, 16U, 24U}) {
            large.at(at++) = static_cast<std::uint8_t>(size >> shift);
        }
    };
    put_size(4, large.size() - 8);
    put_size(static_cast<std::size_t>(chunk - webp.begin()) + 4, detail::kMaxIcc + 2);
    const image::Decoded decoded = image::decode(large);
    CHECK(decoded.error.empty());
    CHECK_FALSE(decoded.image.empty());
    CHECK(decoded.icc.empty());
}

TEST_CASE("icc: a JPEG's profile in several segments, in any order") {
    const auto jpeg = [](const std::vector<std::array<std::uint8_t, 3>>& parts) {
        Bytes out{0xFF, 0xD8};
        for (const auto& [number, count, byte] : parts) {
            out.insert(out.end(), {0xFF, 0xE2, 0, 17});
            put(out, std::string_view{"ICC_PROFILE\0", 12});
            out.insert(out.end(), {number, count, byte});
        }
        out.insert(out.end(), {0xFF, 0xDA, 0, 2});
        return out;
    };
    CHECK(detail::jpeg_icc(jpeg({{1, 2, 'a'}, {2, 2, 'b'}})) == Bytes{'a', 'b'});
    CHECK(detail::jpeg_icc(jpeg({{2, 2, 'b'}, {1, 2, 'a'}})) == Bytes{'a', 'b'});
    CHECK(detail::jpeg_icc(jpeg({{1, 2, 'a'}})).empty());               // one missing
    CHECK(detail::jpeg_icc(jpeg({{0, 2, 'a'}, {2, 2, 'b'}})).empty());  // none is the first
    CHECK(detail::jpeg_icc(jpeg({})).empty());
}
