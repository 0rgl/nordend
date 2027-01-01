#include "layered.hpp"

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zlib.h>

#include <doctest/doctest.h>

#include "nordend/engines/engines.hpp"
#include "nordend/formats/image/load.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/thumbs/cache.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace image = nordend::formats::image;
namespace picture = nordend::picture;
namespace thumbs = nordend::thumbs;
using nordend::test::TempDir;
using picture::Failure;

namespace {

void put16(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFFU));
    out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void put32(std::string& out, std::uint32_t value) {
    put16(out, value & 0xFFFFU);
    put16(out, value >> 16U);
}

void put_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (const unsigned shift : {24U, 16U, 8U, 0U}) {
        out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void put_chunk(std::vector<std::uint8_t>& out, std::string_view type,
               std::span<const std::uint8_t> data) {
    put_be32(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t start = out.size();
    out.insert(out.end(), type.begin(), type.end());
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, static_cast<std::uint32_t>(
                      crc32(0, &out[start], static_cast<uInt>(out.size() - start))));
}

std::string raw_deflate(std::string_view data) {
    z_stream z{};
    REQUIRE(deflateInit2(&z, 1, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::string out(deflateBound(&z, static_cast<uLong>(data.size())), '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));  // NOLINT: zlib API
    z.avail_in = static_cast<uInt>(data.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());  // NOLINT: zlib API
    z.avail_out = static_cast<uInt>(out.size());
    REQUIRE(deflate(&z, Z_FINISH) == Z_STREAM_END);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

std::pair<std::string, std::uint32_t> deflate_zeros(std::uint64_t total_bytes) {
    z_stream z{};
    REQUIRE(deflateInit2(&z, 1, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::array<std::uint8_t, 65'536> zeros{};
    std::array<std::uint8_t, 16'384> chunk{};
    std::string out;
    std::uint32_t crc = 0;
    for (std::uint64_t left = total_bytes; left > 0;) {
        const auto step = static_cast<uInt>(std::min<std::uint64_t>(left, zeros.size()));
        crc = static_cast<std::uint32_t>(crc32(crc, zeros.data(), step));
        z.next_in = zeros.data();
        z.avail_in = step;
        left -= step;
        const int flush = left == 0 ? Z_FINISH : Z_NO_FLUSH;
        while (true) {
            z.next_out = chunk.data();
            z.avail_out = static_cast<uInt>(chunk.size());
            const int status = deflate(&z, flush);
            REQUIRE((status == Z_OK || status == Z_STREAM_END));
            out.append(reinterpret_cast<const char*>(chunk.data()),  // NOLINT: bytes
                       chunk.size() - z.avail_out);
            if (status == Z_STREAM_END || (flush == Z_NO_FLUSH && z.avail_in == 0)) {
                break;
            }
        }
    }
    deflateEnd(&z);
    return {out, crc};
}

struct ZipEntry {
    std::string name;
    std::string data;
    bool deflate{false};
    std::uint16_t flags{0};
    std::optional<std::uint16_t> method{};     // NOLINT(readability-redundant-member-init): GCC
    std::optional<std::uint32_t> said_size{};  // NOLINT(readability-redundant-member-init): GCC
    std::optional<std::uint32_t> said_crc{};   // NOLINT(readability-redundant-member-init): GCC
    bool precompressed{false};
};

std::string make_zip(const std::vector<ZipEntry>& entries) {
    std::string out;
    std::vector<std::uint32_t> locals;
    std::vector<std::string> packed;
    std::vector<std::uint32_t> crcs;
    std::vector<std::uint32_t> sizes;
    for (const ZipEntry& item : entries) {
        const std::string body =
            (!item.precompressed && item.deflate) ? raw_deflate(item.data) : item.data;
        const std::uint32_t crc = item.said_crc.value_or(static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(item.data.data()),  // NOLINT: zlib API
                  static_cast<uInt>(item.data.size()))));
        const std::uint32_t size =
            item.said_size.value_or(static_cast<std::uint32_t>(item.data.size()));
        const std::uint16_t method = item.method.value_or(item.deflate ? 8U : 0U);
        locals.push_back(static_cast<std::uint32_t>(out.size()));
        put32(out, 0x04034B50);
        put16(out, 20);
        put16(out, item.flags);
        put16(out, method);
        put16(out, 0);
        put16(out, 0x5B6F);
        put32(out, crc);
        put32(out, static_cast<std::uint32_t>(body.size()));
        put32(out, size);
        put16(out, static_cast<std::uint32_t>(item.name.size()));
        put16(out, 0);
        out += item.name;
        out += body;
        packed.push_back(body);
        crcs.push_back(crc);
        sizes.push_back(size);
    }
    const auto dir_offset = static_cast<std::uint32_t>(out.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ZipEntry& item = entries[i];
        put32(out, 0x02014B50);
        put16(out, (3U << 8U) | 20U);
        put16(out, 20);
        put16(out, item.flags);
        put16(out, item.method.value_or(item.deflate ? 8U : 0U));
        put16(out, 0);
        put16(out, 0x5B6F);
        put32(out, crcs[i]);
        put32(out, static_cast<std::uint32_t>(packed[i].size()));
        put32(out, sizes[i]);
        put16(out, static_cast<std::uint32_t>(item.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, 0100644U << 16U);
        put32(out, locals[i]);
        out += item.name;
    }
    const auto dir_size = static_cast<std::uint32_t>(out.size()) - dir_offset;
    put32(out, 0x06054B50);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put32(out, dir_size);
    put32(out, dir_offset);
    put16(out, 0);
    return out;
}

std::string read_file(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::ifstream in{path, std::ios::binary};
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

std::string solid_png(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g,
                      std::uint8_t b, std::uint8_t a = 255, const picture::PngText& text = {}) {
    picture::Image img{
        .width = w, .height = h, .rgba = std::vector<std::uint8_t>(std::size_t{w} * h * 4)};
    for (std::size_t i = 0; i < img.rgba.size(); i += 4) {
        img.rgba[i] = r;
        img.rgba[i + 1] = g;
        img.rgba[i + 2] = b;
        img.rgba[i + 3] = a;
    }
    const std::vector<std::uint8_t> encoded = picture::encode_png(img, text);
    REQUIRE_FALSE(encoded.empty());
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};  // NOLINT: bytes
}

std::string png_with_ihdr(std::uint32_t w, std::uint32_t h, std::uint8_t depth,
                          std::span<const std::uint8_t> idat) {
    std::vector<std::uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<std::uint8_t> ihdr;
    put_be32(ihdr, w);
    put_be32(ihdr, h);
    ihdr.insert(ihdr.end(), {depth, 6, 0, 0, 0});
    put_chunk(out, "IHDR", ihdr);
    put_chunk(out, "IDAT", idat);
    put_chunk(out, "IEND", {});
    return {reinterpret_cast<const char*>(out.data()), out.size()};  // NOLINT: bytes
}

std::string solid_png_16bit(std::uint32_t w, std::uint32_t h, std::uint16_t r, std::uint16_t g,
                            std::uint16_t b, std::uint16_t a) {
    std::vector<std::uint8_t> raw;
    raw.reserve(std::size_t{h} * (1 + (std::size_t{w} * 8)));
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        for (std::uint32_t x = 0; x < w; ++x) {
            for (const std::uint16_t ch : {r, g, b, a}) {
                raw.push_back(static_cast<std::uint8_t>(ch >> 8U));
                raw.push_back(static_cast<std::uint8_t>(ch & 0xFFU));
            }
        }
    }
    std::vector<std::uint8_t> idat(compressBound(static_cast<uLong>(raw.size())));
    auto len = static_cast<uLongf>(idat.size());
    REQUIRE(compress2(idat.data(), &len, raw.data(), static_cast<uLong>(raw.size()), 1) == Z_OK);
    idat.resize(len);
    return png_with_ihdr(w, h, 16, idat);
}

std::string png_with_swapped_rg_icc(std::string_view png) {
    std::vector<std::uint8_t> data;
    std::vector<std::uint8_t> table;
    const auto put_str = [](std::vector<std::uint8_t>& to, std::string_view s) {
        to.insert(to.end(), s.begin(), s.end());
    };
    constexpr std::array<std::array<double, 3>, 3> primaries{{
        {0.38515, 0.71687, 0.09708},
        {0.43607, 0.22249, 0.01392},
        {0.14307, 0.06061, 0.71410},
    }};
    std::vector<std::uint8_t> curve;
    put_str(curve, std::string_view{"curv\0\0\0\0\0\0\0\x01\x02\x33", 14});
    constexpr std::array<std::string_view, 3> kXyz{"rXYZ", "gXYZ", "bXYZ"};
    constexpr std::array<std::string_view, 3> kTrc{"rTRC", "gTRC", "bTRC"};
    for (std::size_t c = 0; c < 3; ++c) {
        std::vector<std::uint8_t> xyz;
        put_str(xyz, std::string_view{"XYZ \0\0\0\0", 8});
        for (const double v : primaries.at(c)) {
            put_be32(xyz, static_cast<std::uint32_t>(static_cast<std::int32_t>(v * 65536.0)));
        }
        for (const auto& [tag, val] :
             std::array{std::pair{kXyz.at(c), &xyz}, std::pair{kTrc.at(c), &curve}}) {
            put_str(table, tag);
            put_be32(table, static_cast<std::uint32_t>(128 + 4 + (6 * 12) + data.size()));
            put_be32(table, static_cast<std::uint32_t>(val->size()));
            data.insert(data.end(), val->begin(), val->end());
        }
    }
    std::vector<std::uint8_t> profile(128, 0);
    std::ranges::copy(std::string_view{"mntrRGB XYZ "}, profile.begin() + 12);
    std::ranges::copy(std::string_view{"acsp"}, profile.begin() + 36);
    put_be32(profile, 6);
    profile.insert(profile.end(), table.begin(), table.end());
    profile.insert(profile.end(), data.begin(), data.end());

    std::vector<std::uint8_t> packed(compressBound(static_cast<uLong>(profile.size())));
    auto len = static_cast<uLongf>(packed.size());
    REQUIRE(compress2(packed.data(), &len, profile.data(), static_cast<uLong>(profile.size()), 1) ==
            Z_OK);
    packed.resize(len);
    std::vector<std::uint8_t> iccp{'s', 'w', 'a', 'p', 0, 0};
    iccp.insert(iccp.end(), packed.begin(), packed.end());
    std::vector<std::uint8_t> out(png.begin(), png.begin() + 33);
    put_chunk(out, "iCCP", iccp);
    out.insert(out.end(), png.begin() + 33, png.end());
    return {reinterpret_cast<const char*>(out.data()), out.size()};  // NOLINT: bytes
}

ZipEntry bomb_entry(std::string name) {
    const std::uint64_t over = image::detail::kMaxLayeredPngBytes + 1;
    const auto [body, crc] = deflate_zeros(over);
    return {.name = std::move(name),
            .data = body,
            .deflate = true,
            .said_size = static_cast<std::uint32_t>(over),
            .said_crc = crc,
            .precompressed = true};
}

class FileSizeLimit {
public:
    explicit FileSizeLimit(rlim_t bytes) {
        if (::getrlimit(RLIMIT_FSIZE, &saved_) == 0) {
            struct sigaction ignore{};
            ignore.sa_handler = SIG_IGN;
            if (::sigaction(SIGXFSZ, &ignore, &saved_sig_) == 0) {
                rlimit tight = saved_;
                tight.rlim_cur = std::min(saved_.rlim_cur, bytes);
                active_ = ::setrlimit(RLIMIT_FSIZE, &tight) == 0;
                if (!active_) {
                    ::sigaction(SIGXFSZ, &saved_sig_, nullptr);
                }
            }
        }
    }

    ~FileSizeLimit() {
        if (active_) {
            ::setrlimit(RLIMIT_FSIZE, &saved_);
            ::sigaction(SIGXFSZ, &saved_sig_, nullptr);
        }
    }

    [[nodiscard]] bool active() const noexcept { return active_; }

    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;
    FileSizeLimit(FileSizeLimit&&) = delete;
    FileSizeLimit& operator=(FileSizeLimit&&) = delete;

private:
    rlimit saved_{};
    struct sigaction saved_sig_{};
    bool active_{false};
};

picture::Loaded load_bytes(std::string_view bytes, std::uint32_t max_w, std::uint32_t max_h) {
    const int fd = ::memfd_create("layered-test", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    picture::Loaded loaded = image::load(fd, max_w, max_h);
    ::close(fd);
    return loaded;
}

picture::Loaded load_bytes_capped(std::string_view bytes, std::uint32_t max_w, std::uint32_t max_h,
                                  rlim_t fsize_cap) {
    const int fd = ::memfd_create("layered-test", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    bool active = false;
    picture::Loaded loaded;
    {
        const FileSizeLimit limit{fsize_cap};
        active = limit.active();
        if (active) {
            loaded = image::load(fd, max_w, max_h);
        }
    }
    ::close(fd);
    REQUIRE(active);
    return loaded;
}

std::array<int, 4> center_pixel(const picture::Image& img) {
    REQUIRE_FALSE(img.empty());
    const std::size_t at = (((img.height / 2) * img.width) + (img.width / 2)) * 4;
    return {img.rgba[at], img.rgba[at + 1], img.rgba[at + 2], img.rgba[at + 3]};
}

}  // namespace

TEST_CASE("layered: selection by size, single-image archives, and duplicates") {
    const std::string small_red = solid_png(64, 48, 220, 20, 20);
    const std::string full_blue = solid_png(200, 150, 20, 40, 220);

    for (const char* small_name : {"Thumbnails/thumbnail.png", "preview.png"}) {
        CAPTURE(small_name);
        const std::string both = make_zip({
            {.name = small_name, .data = small_red, .deflate = true},
            {.name = "mergedimage.png", .data = full_blue, .deflate = true},
        });

        struct Case {
            std::uint32_t side;
            std::uint32_t w;
            std::uint32_t h;
            bool preview;
        };

        for (const Case& c : std::array<Case, 5>{{{64, 64, 48, true},
                                                  {32, 32, 24, true},
                                                  {128, 128, 96, false},
                                                  {1024, 200, 150, false},
                                                  {0, 200, 150, false}}}) {
            const picture::Loaded loaded = load_bytes(both, c.side, c.side);
            REQUIRE(loaded.failure == Failure::none);
            CHECK(loaded.from_preview == c.preview);
            CHECK(loaded.image.width == c.w);
            CHECK(loaded.image.height == c.h);
            CHECK((center_pixel(loaded.image)[c.preview ? 0 : 2] > 200));
            CHECK(loaded.full_width == 200);
            CHECK(loaded.full_height == 150);
            CHECK(loaded.shown_width == 200);
            CHECK(loaded.shown_height == 150);
        }

        // Only small (.krz or old .ora): thumbnails and Quick Look both show the small preview.
        const std::string only_small =
            make_zip({{.name = small_name, .data = small_red, .deflate = true}});
        for (const std::uint32_t side : {64U, 256U, 1024U, 0U}) {
            const picture::Loaded loaded = load_bytes(only_small, side, side);
            REQUIRE(loaded.failure == Failure::none);
            CHECK(loaded.from_preview);
            CHECK(loaded.full_width == 0);
            CHECK(loaded.shown_width == 64);
            CHECK(loaded.shown_height == 48);
            CHECK(center_pixel(loaded.image)[0] > 200);
        }
    }

    // Only full.
    const std::string only_full =
        make_zip({{.name = "mergedimage.png", .data = full_blue, .deflate = true}});
    const picture::Loaded thumb = load_bytes(only_full, 64, 64);
    REQUIRE(thumb.failure == Failure::none);
    CHECK_FALSE(thumb.from_preview);
    CHECK(thumb.image.width == 64);
    CHECK(thumb.full_width == 200);

    // Duplicate entry names: the first wins, even when broken.
    const std::string dup = make_zip({
        {.name = "mergedimage.png", .data = small_red},
        {.name = "mergedimage.png", .data = full_blue},
    });
    const picture::Loaded first = load_bytes(dup, 1024, 1024);
    REQUIRE(first.failure == Failure::none);
    CHECK(center_pixel(first.image)[0] > 200);

    const std::string dup_bad = make_zip({
        {.name = "mergedimage.png", .data = small_red, .flags = 0x0001},
        {.name = "mergedimage.png", .data = full_blue},
    });
    CHECK(load_bytes(dup_bad, 1024, 1024).failure == Failure::damaged);

    // Full dimensions are read from mergedimage.png even when it exceeds the 64 KiB header read
    // cap; a broken mergedimage.png header leaves zeros without failing the small thumbnail.
    const std::string big_full =
        solid_png(200, 150, 20, 40, 220, 255, {{"pad", std::string(90'000, 'x')}});
    REQUIRE(big_full.size() > 65'536);
    const std::string with_big_full = make_zip({
        {.name = "preview.png", .data = small_red, .deflate = true},
        {.name = "mergedimage.png", .data = big_full, .deflate = true},
    });
    const picture::Loaded from_small_big = load_bytes(with_big_full, 64, 64);
    REQUIRE(from_small_big.failure == Failure::none);
    CHECK(from_small_big.from_preview);
    CHECK(from_small_big.full_width == 200);
    CHECK(from_small_big.full_height == 150);
    CHECK(from_small_big.shown_width == 200);
    CHECK(from_small_big.shown_height == 150);

    for (const ZipEntry& broken_full : std::vector<ZipEntry>{
             {.name = "mergedimage.png", .data = "not a png"},
             {.name = "mergedimage.png", .data = full_blue, .flags = 0x0001},
         }) {
        const std::string zip = make_zip({{.name = "preview.png", .data = small_red}, broken_full});
        const picture::Loaded loaded = load_bytes(zip, 64, 64);
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.from_preview);
        CHECK(loaded.full_width == 0);
        CHECK(loaded.full_height == 0);
        CHECK(loaded.shown_width == 0);
        CHECK(loaded.shown_height == 0);
    }
}

TEST_CASE("layered: fallback when one candidate fails and failure table when none succeeds") {
    const std::string small_red = solid_png(64, 48, 220, 20, 20);
    const std::string full_blue = solid_png(200, 150, 20, 40, 220);
    constexpr std::array<std::uint8_t, 11> kEmptyZlib{0x78, 0x01, 0x01, 0x00, 0x00, 0xFF,
                                                      0xFF, 0x00, 0x00, 0x00, 0x01};
    const std::string huge_pixels = png_with_ihdr(20'000, 20'000, 8, kEmptyZlib);
    const std::string bad_idat = png_with_ihdr(64, 48, 8, std::span{kEmptyZlib}.first(2));
    const ZipEntry bomb_full = bomb_entry("mergedimage.png");
    const ZipEntry bomb_small = bomb_entry("preview.png");

    // Full over limit (bytes or pixels) or broken, with a good small image: falls back to small.
    for (const ZipEntry& bad_full : std::vector<ZipEntry>{
             bomb_full,
             {.name = "mergedimage.png", .data = huge_pixels, .deflate = true},
             {.name = "mergedimage.png", .data = "not a png"},
             {.name = "mergedimage.png", .data = full_blue, .flags = 0x0001},
         }) {
        const std::string zip = make_zip({{.name = "preview.png", .data = small_red}, bad_full});
        const picture::Loaded loaded = load_bytes(zip, 1024, 1024);
        REQUIRE(loaded.failure == Failure::none);
        CHECK(loaded.from_preview);
        CHECK(center_pixel(loaded.image)[0] > 200);
    }

    // Small over limit (bytes or pixels) or broken, with a good full image: falls back to full.
    for (const ZipEntry& bad_small : std::vector<ZipEntry>{
             bomb_small,
             {.name = "preview.png", .data = huge_pixels, .deflate = true},
             {.name = "preview.png", .data = "corrupt"},
             {.name = "preview.png", .data = small_red, .flags = 0x0001},
         }) {
        const std::string zip =
            make_zip({bad_small, {.name = "mergedimage.png", .data = full_blue}});
        const picture::Loaded loaded = load_bytes(zip, 64, 64);
        REQUIRE(loaded.failure == Failure::none);
        CHECK_FALSE(loaded.from_preview);
        CHECK(center_pixel(loaded.image)[2] > 200);
    }

    // When both fail, the first failure wins.
    const std::string both_bad =
        make_zip({bomb_small, {.name = "mergedimage.png", .data = "not a png"}});
    CHECK(load_bytes(both_bad, 64, 64).failure == Failure::too_large);

    const std::string full_too_large_small_corrupt =
        make_zip({{.name = "preview.png", .data = bad_idat}, bomb_full});
    CHECK(load_bytes(full_too_large_small_corrupt, 128, 128).failure == Failure::too_large);

    // Transient unreadable on full must not fall back to small and replaces earlier lasting
    // errors; transient unreadable on small still uses full when full succeeds.
    const std::string padded_full =
        solid_png(200, 150, 20, 40, 220, 255, {{"pad", std::string(8192, 'a')}});
    const std::string padded_small =
        solid_png(64, 48, 220, 20, 20, 255, {{"pad", std::string(8192, 'b')}});
    constexpr rlim_t kFsizeCap = 2048;
    REQUIRE(small_red.size() < kFsizeCap);
    REQUIRE(full_blue.size() < kFsizeCap);
    REQUIRE(padded_full.size() > kFsizeCap);
    REQUIRE(padded_small.size() > kFsizeCap);

    const std::string full_efbig_good_small = make_zip({
        {.name = "preview.png", .data = small_red},
        {.name = "mergedimage.png", .data = padded_full},
    });
    CHECK(load_bytes_capped(full_efbig_good_small, 128, 128, kFsizeCap).failure ==
          Failure::unreadable);

    const std::string full_efbig_bad_small = make_zip({
        {.name = "preview.png", .data = "not a png"},
        {.name = "mergedimage.png", .data = padded_full},
    });
    CHECK(load_bytes_capped(full_efbig_bad_small, 128, 128, kFsizeCap).failure ==
          Failure::unreadable);

    const std::string small_efbig_good_full = make_zip({
        {.name = "preview.png", .data = padded_small},
        {.name = "mergedimage.png", .data = full_blue},
    });
    const picture::Loaded recovered = load_bytes_capped(small_efbig_good_full, 64, 64, kFsizeCap);
    REQUIRE(recovered.failure == Failure::none);
    CHECK_FALSE(recovered.from_preview);
    CHECK(center_pixel(recovered.image)[2] > 200);

    // Table of archives with no usable image.
    const std::string jpg = read_file(fs::path{NORDEND_TEST_DATA} / "image" / "blocks.jpg");
    REQUIRE_FALSE(jpg.empty());

    struct BadCase {
        const char* label;
        std::vector<ZipEntry> entries;
        Failure expected;
    };

    const std::vector<BadCase> cases{
        {"neither", {{.name = "maindoc.xml", .data = "<DOC/>"}}, Failure::unknown_format},
        {"exact case", {{.name = "MergedImage.png", .data = small_red}}, Failure::unknown_format},
        {"dot prefix", {{.name = "./preview.png", .data = small_red}}, Failure::unknown_format},
        {"lying smaller",
         {{.name = "mergedimage.png", .data = small_red, .deflate = true, .said_size = 10U}},
         Failure::damaged},
        {"lying larger",
         {{.name = "mergedimage.png", .data = small_red, .deflate = true, .said_size = 50'000U}},
         Failure::damaged},
        {"lying 4 GiB",
         {{.name = "mergedimage.png",
           .data = small_red,
           .deflate = true,
           .said_size = 0xFFFFFFFFU}},
         Failure::too_large},
        {"over byte cap", {bomb_full}, Failure::too_large},
        {"over pixel cap",
         {{.name = "mergedimage.png", .data = huge_pixels, .deflate = true}},
         Failure::too_large},
        {"encrypted pkware",
         {{.name = "mergedimage.png", .data = small_red, .flags = 0x0001}},
         Failure::damaged},
        {"encrypted aes",
         {{.name = "preview.png", .data = small_red, .method = 99U}},
         Failure::damaged},
        {"empty", {{.name = "mergedimage.png", .data = ""}}, Failure::damaged},
        {"text", {{.name = "mergedimage.png", .data = "not a png"}}, Failure::damaged},
        {"corrupt png",
         {{.name = "mergedimage.png", .data = "\x89PNG\r\n\x1A\nxx"}},
         Failure::damaged},
        {"jpeg disguised", {{.name = "mergedimage.png", .data = jpg}}, Failure::damaged},
    };
    for (const BadCase& c : cases) {
        CAPTURE(c.label);
        CHECK(load_bytes(make_zip(c.entries), 128, 128).failure == c.expected);
    }

    // Truncated ZIP.
    const std::string valid_zip =
        make_zip({{.name = "mergedimage.png", .data = small_red, .deflate = true}});
    for (std::size_t cut = 4; cut < valid_zip.size(); cut += 19) {
        CAPTURE(cut);
        CHECK(load_bytes(valid_zip.substr(0, cut), 128, 128).failure == Failure::damaged);
    }
}

TEST_CASE("layered: 16-bit PNG and ICC profile match standalone PNG") {
    const std::string ora16 = make_zip({
        {.name = "mergedimage.png",
         .data = solid_png_16bit(40, 24, 0xCC00U, 0x4400U, 0x1100U, 0x8000U),
         .deflate = true},
    });
    const picture::Loaded loaded16 = load_bytes(ora16, 128, 128);
    REQUIRE(loaded16.failure == Failure::none);
    const auto p = center_pixel(loaded16.image);
    CHECK(std::abs(p[0] - 0xCC) <= 1);
    CHECK(std::abs(p[1] - 0x44) <= 1);
    CHECK(std::abs(p[2] - 0x11) <= 1);
    CHECK(std::abs(p[3] - 0x80) <= 1);

    const std::string red_icc = png_with_swapped_rg_icc(solid_png(24, 24, 220, 20, 20));
    const std::string ora_icc =
        make_zip({{.name = "mergedimage.png", .data = red_icc, .deflate = true}});
    const picture::Loaded plain = load_bytes(red_icc, 64, 64);
    const picture::Loaded layered = load_bytes(ora_icc, 64, 64);
    REQUIRE(plain.failure == Failure::none);
    REQUIRE(layered.failure == Failure::none);
    CHECK(layered.image.rgba == plain.image.rgba);
    CHECK(center_pixel(layered.image)[1] > 180);
}

TEST_CASE("layered integration: engines, thumbnails cache, and caged nordend-preview") {
    const TempDir dir;
    const auto write_file = [](const fs::path& path, std::string_view bytes) {
        std::ofstream out{path, std::ios::binary};
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return path;
    };
    const std::string small_red = solid_png(160, 120, 220, 20, 20);
    const std::string full_blue = solid_png(400, 300, 20, 40, 220);

    const fs::path kra =
        write_file(dir.path / "painting.kra",
                   make_zip({{.name = "preview.png", .data = small_red, .deflate = true},
                             {.name = "mergedimage.png", .data = full_blue, .deflate = true}}));
    const fs::path krz =
        write_file(dir.path / "archive.krz",
                   make_zip({{.name = "preview.png", .data = small_red, .deflate = true}}));

    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const std::shared_ptr<const nordend::engines::Registry> engines = nordend::engines::installed();
    for (const char* name : {"painting.kra", "archive.krz", "canvas.ora"}) {
        const nordend::fs::MimeId id = mime->by_name(name).mime;
        REQUIRE(id != nordend::fs::kUnknownMime);
        const nordend::engines::Family* family = engines->find(*mime, id);
        REQUIRE(family != nullptr);
        CHECK(family->shows == nordend::engines::Shows::picture);
        CHECK(family->thumbnails);
        CHECK(nordend::preview::provider_for(*mime, id).kind() == nordend::preview::Kind::image);
    }
    const nordend::fs::MimeId zip_id = mime->by_name("plain.zip").mime;
    CHECK(engines->find(*mime, zip_id)->shows == nordend::engines::Shows::archive);

    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};
    const thumbs::Thumbnail small_t = cache.get(kra, thumbs::Size::normal);
    REQUIRE(small_t.source == thumbs::Source::preview);
    CHECK(center_pixel(small_t.image)[0] > 200);
    const thumbs::Thumbnail large_t = cache.get(kra, thumbs::Size::large);
    REQUIRE(large_t.source == thumbs::Source::decoded);
    CHECK(center_pixel(large_t.image)[2] > 200);

    nordend::isolate::HelperOptions helper_options;
    helper_options.program = NORDEND_PREVIEW_HELPER;
    nordend::isolate::Helpers helpers{helper_options};

    const picture::Loaded caged_thumb =
        helpers.load({.path = kra, .max_width = 128, .max_height = 128});
    REQUIRE_MESSAGE(caged_thumb.failure == Failure::none, caged_thumb.detail);
    CHECK(caged_thumb.from_preview);
    CHECK(center_pixel(caged_thumb.image)[0] > 200);

    const picture::Loaded caged_ql =
        helpers.load({.path = kra, .max_width = 1024, .max_height = 1024});
    REQUIRE_MESSAGE(caged_ql.failure == Failure::none, caged_ql.detail);
    CHECK_FALSE(caged_ql.from_preview);
    CHECK(caged_ql.full_width == 400);
    CHECK(center_pixel(caged_ql.image)[2] > 200);

    const picture::Loaded caged_krz =
        helpers.load({.path = krz, .max_width = 1024, .max_height = 1024});
    REQUIRE_MESSAGE(caged_krz.failure == Failure::none, caged_krz.detail);
    CHECK(caged_krz.from_preview);
    CHECK(center_pixel(caged_krz.image)[0] > 200);
}
