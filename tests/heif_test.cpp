#include "nordend/formats/heif/heif.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ios>
#include <libheif/heif.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>

#include <doctest/doctest.h>

#include "nordend/formats/image/load.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/picture/load.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace heif = nordend::formats::heif;
namespace image = nordend::formats::image;
namespace isolate = nordend::isolate;
namespace picture = nordend::picture;
using nordend::test::TempDir;
using picture::Failure;

namespace {

constexpr const char* kPlugins = "LIBHEIF_PLUGIN_PATH";
const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

// $LIBHEIF_PLUGIN_PATH for as long as it lives, for the helpers started meanwhile.
class PluginPath {
public:
    explicit PluginPath(const char* path) {
        if (const char* before = std::getenv(kPlugins)) {  // NOLINT(concurrency-mt-unsafe)
            before_ = before;
        }
        if (path != nullptr) {
            ::setenv(kPlugins, path, 1);  // NOLINT(concurrency-mt-unsafe)
        }
    }

    ~PluginPath() {
        if (before_) {
            ::setenv(kPlugins, before_->c_str(), 1);  // NOLINT(concurrency-mt-unsafe)
        } else {
            ::unsetenv(kPlugins);  // NOLINT(concurrency-mt-unsafe)
        }
    }

    PluginPath(const PluginPath&) = delete;
    PluginPath& operator=(const PluginPath&) = delete;
    PluginPath(PluginPath&&) = delete;
    PluginPath& operator=(PluginPath&&) = delete;

private:
    std::optional<std::string> before_;
};

// Read in this process.
template <typename Read>
auto with_file(const fs::path& path, const Read& read) {
    static const bool ready = [] {
        const PluginPath kept{nullptr};  // load_decoders changes it
        heif::load_decoders();
        return true;
    }();
    REQUIRE(ready);
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    auto result = read(fd);
    ::close(fd);
    return result;
}

picture::Loaded load(const fs::path& path, std::uint32_t side = 128) {
    return with_file(path, [&](int fd) { return heif::load(fd, side, side); });
}

std::string bytes_of(const fs::path& path) {
    std::string bytes(fs::file_size(path), '\0');
    std::ifstream file{path, std::ios::binary};
    REQUIRE(file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())));
    return bytes;
}

isolate::HelperOptions caged() {
    isolate::HelperOptions options;
    options.program = NORDEND_HEIF_HELPER;
    options.max_helpers = 1;
    return options;
}

picture::LoadRequest request(const fs::path& path) {
    return {.path = path, .max_width = 128, .max_height = 128};
}

// Fedora, for one, leaves libheif's HEVC decoder to another repository.
bool no_hevc() {
    const bool missing = load(kData / "shot.heic").failure == Failure::no_hevc_decoder;
    if (missing) {
        MESSAGE("libheif has no HEVC decoder: skipped");
    }
    return missing;
}

using Colour = std::array<int, 4>;

// Whether the pixel is colour, give or take what a lossy codec changes.
bool near(const picture::Image& image, std::uint32_t x, std::uint32_t y, const Colour& colour) {
    const std::size_t at = ((std::size_t{y} * image.width) + x) * 4;
    REQUIRE(at + 4 <= image.rgba.size());
    for (std::size_t i = 0; i < colour.size(); ++i) {
        if (std::abs(int{image.rgba[at + i]} - colour.at(i)) > 12) {
            return false;
        }
    }
    return true;
}

constexpr Colour kRed{255, 0, 0, 255};
constexpr Colour kBlue{0, 0, 255, 255};
constexpr Colour kBlack{0, 0, 0, 255};

}  // namespace

TEST_CASE("heif: an AVIF with its transparency") {
    const picture::Loaded loaded = load(kData / "blocks.avif");
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK(loaded.full_width == 48);
    CHECK(loaded.full_height == 32);
    CHECK_FALSE(loaded.from_preview);
    CHECK(near(loaded.image, 8, 8, kRed));
    CHECK(near(loaded.image, 40, 8, kBlue));
    CHECK(near(loaded.image, 24, 24, kBlack));
    CHECK(near(loaded.image, 8, 24, {255, 255, 255, 128}));
}

TEST_CASE("heif: a turned HEIC is turned once, though its EXIF says so too") {
    if (no_hevc()) {
        return;
    }
    const picture::Loaded loaded = load(kData / "shot.heic");
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    // As the JPEG it was made from, which has the EXIF orientation alone.
    const picture::Loaded jpeg = image::load(request(kData / "blocks-orient6.jpg"));
    CHECK(loaded.full_width == 32);
    CHECK(loaded.full_height == 48);
    REQUIRE(loaded.image.rgba.size() == jpeg.image.rgba.size());
    for (const auto& [x, y] : {std::pair{8U, 8U}, {24U, 8U}, {8U, 24U}, {24U, 40U}}) {
        CAPTURE(x);
        CAPTURE(y);
        const std::size_t at = ((std::size_t{y} * 32) + x) * 4;
        CHECK(near(loaded.image, x, y,
                   {jpeg.image.rgba[at], jpeg.image.rgba[at + 1], jpeg.image.rgba[at + 2], 255}));
    }
}

TEST_CASE("heif: a photo in tiles, scaled into its box") {
    if (no_hevc()) {
        return;
    }
    const picture::Loaded loaded = load(kData / "grid.heic", 32);
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK(loaded.full_width == 128);
    CHECK(loaded.full_height == 64);
    CHECK(loaded.image.width == 32);
    CHECK(loaded.image.height == 16);
    CHECK(near(loaded.image, 4, 8, kRed));
    CHECK(near(loaded.image, 28, 8, kBlue));
}

TEST_CASE("heif: what a photo says about itself, its size as shown") {
    const picture::PhotoInfo info =
        with_file(kData / "shot.heic", [](int fd) { return heif::read_photo_info(fd); });
    CHECK(info.width == 32);
    CHECK(info.height == 48);
    CHECK(info.camera == "OM-1");
    CHECK(info.lens == "OLYMPUS M.12-100mm F4.0");
    CHECK(info.exposure_time == "1/2000 s");
    CHECK(info.aperture == "F5.6");
    CHECK(info.iso == "200");
    CHECK(info.taken == "2026-08-31 16:34");
    const picture::PhotoInfo plain =
        with_file(kData / "blocks.avif", [](int fd) { return heif::read_photo_info(fd); });
    CHECK(plain.width == 48);
    CHECK(plain.camera.empty());
}

TEST_CASE("heif: colours multiplied by their alpha are divided by it again") {
    const picture::Loaded loaded = load(kData / "premultiplied.avif");
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK(near(loaded.image, 8, 8, kRed));
    CHECK(near(loaded.image, 24, 24, kBlack));
    CHECK(near(loaded.image, 8, 24, {255, 255, 255, 128}));
}

TEST_CASE("heif: a stored preview is shown when it is large enough") {
    // 64x64, with a 16x16 preview.
    const fs::path path = kData / "with-thumbnail.avif";
    const picture::Loaded small = load(path, 16);
    REQUIRE_MESSAGE(small.failure == Failure::none, small.detail);
    CHECK(small.from_preview);
    CHECK(small.image.width == 16);
    CHECK(near(small.image, 8, 8, kRed));
    // The photo's size, not the preview's.
    CHECK(small.full_width == 64);
    CHECK(small.full_height == 64);
    const picture::Loaded larger = load(path, 17);
    CHECK(larger.failure == Failure::none);
    CHECK_FALSE(larger.from_preview);
    CHECK(larger.image.width == 17);
}

TEST_CASE("heif: a preview that is broken or not like the photo is passed over") {
    const TempDir dir;
    const std::string whole = bytes_of(kData / "with-thumbnail.avif");
    const auto second = [&](std::string_view what) {
        const std::size_t at = whole.find(what, whole.find(what) + what.size());
        REQUIRE(at != std::string::npos);
        return at;
    };
    std::string broken = whole;
    broken.replace(second("av01"), 4, "none");
    dir.write("broken.avif", broken);
    std::string wide = whole;  // 16x8, as "ispe" says: version and flags, width, height
    wide.replace(second("ispe") + 12, 4, std::string_view{"\0\0\0\x08", 4});
    dir.write("wide.avif", wide);
    for (const char* name : {"broken.avif", "wide.avif"}) {
        CAPTURE(name);
        const picture::Loaded loaded = load(dir.path / name, 16);
        REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
        CHECK_FALSE(loaded.from_preview);
        CHECK(near(loaded.image, 8, 8, kRed));
    }
}

TEST_CASE("heif: a preview turned another way than the photo is passed over") {
    const TempDir dir;
    const std::string both = bytes_of(kData / "turned-thumbnail.avif");
    // "ipma" ends with the preview's: item 2, its 5 properties, the last the turn it shares with
    // the photo. There it gets one of the others again.
    std::string photo_only = both;
    const std::size_t turn = both.find(std::string_view{"\0\x02\x05\x81", 4}) + 7;
    REQUIRE(turn < both.size());
    REQUIRE(both[turn] == '\x85');
    photo_only[turn] = '\x04';
    for (const std::string_view kind : {"irot", "imir"}) {  // upside down either way
        CAPTURE(kind);
        for (const bool alike : {true, false}) {
            CAPTURE(alike);
            std::string bytes = alike ? both : photo_only;
            bytes.replace(bytes.find("irot"), 4, kind);
            dir.write("turned.avif", bytes);
            const picture::Loaded loaded = load(dir.path / "turned.avif", 16);
            REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
            CHECK(loaded.from_preview == alike);
            CHECK(near(loaded.image, 8, 3, kBlue));
            CHECK(near(loaded.image, 8, 12, kRed));
        }
    }
}

TEST_CASE("heif: a preview that does not say its colours are multiplied is passed over") {
    const picture::Loaded loaded = load(kData / "premultiplied-thumbnail.avif", 16);
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK_FALSE(loaded.from_preview);
    CHECK(near(loaded.image, 8, 8, {255, 0, 0, 128}));
}

TEST_CASE("heif: the primary image says which decoder is needed, not the others") {
    const TempDir dir;
    std::string bytes = bytes_of(kData / "with-thumbnail.avif");
    // The second image's type, the thumbnail's.
    const std::size_t second = bytes.find("av01", bytes.find("av01") + 4);
    REQUIRE(second != std::string::npos);
    bytes.replace(second, 4, "hvc1");
    dir.write("mixed.avif", bytes);
    const picture::Loaded loaded = load(dir.path / "mixed.avif");
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK(near(loaded.image, 32, 32, kRed));
}

TEST_CASE("heif: another codec is a format not known, not a damaged file") {
    // JPEG 2000: read only where it is built into libheif.
    const Failure failure = load(kData / "jpeg2000.heif").failure;
    CHECK((failure == Failure::none || failure == Failure::unknown_format));
}

TEST_CASE("heif: a file too large for a photo is refused before it is read") {
    const TempDir dir;
    const fs::path path = dir.path / "huge.heic";
    dir.write("huge.heic", bytes_of(kData / "shot.heic"));
    fs::resize_file(path, (std::uintmax_t{512} << 20U) + 1);  // a hole: no room taken
    const picture::Loaded loaded = load(path);
    CHECK(loaded.failure == Failure::too_large);
    CHECK(loaded.detail == "file too large");
    CHECK(with_file(path, [](int fd) { return heif::read_photo_info(fd); }).camera.empty());
}

TEST_CASE("heif: a large file without an ftyp header is refused as unknown format") {
    const TempDir dir;
    const fs::path path = dir.path / "huge.bin";
    dir.write("huge.bin", "not a HEIF file");
    fs::resize_file(path, (std::uintmax_t{512} << 20U) + 1);  // a hole: no room taken
    const picture::Loaded loaded = load(path);
    CHECK(loaded.failure == Failure::unknown_format);
    const picture::PhotoInfo info =
        with_file(path, [](int fd) { return heif::read_photo_info(fd); });
    CHECK(info.width == 0);
    CHECK(info.camera.empty());
}

TEST_CASE("heif: the colours of the photo's profile, shown as sRGB") {
    const picture::Loaded loaded = load(kData / "p3.avif", 16);  // sRGB's red in Display P3
    REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
    CHECK(near(loaded.image, 8, 8, kRed));
}

TEST_CASE("heif: a preview has its own profile's colours, else the photo's") {
    constexpr Colour kStored{234, 51, 35, 255};  // sRGB's red, as Display P3 writes it
    const picture::Loaded without = load(kData / "p3-preview.avif", 16);
    REQUIRE_MESSAGE(without.failure == Failure::none, without.detail);
    CHECK(without.from_preview);
    CHECK(near(without.image, 8, 8, kRed));

    // The profile moved from the photo to its preview: each one's list of properties, in "ipma",
    // names it as the second and the nclx as the third.
    const TempDir dir;
    std::string bytes = bytes_of(kData / "p3-preview.avif");
    const std::size_t at = bytes.find("ipma");
    REQUIRE(at != std::string::npos);
    char& of_photo = bytes.at(at + 16);
    char& of_preview = bytes.at(at + 24);
    REQUIRE(of_photo == 2);
    REQUIRE(of_preview == 3);
    std::swap(of_photo, of_preview);
    dir.write("own.avif", bytes);
    const picture::Loaded own = load(dir.path / "own.avif", 16);
    REQUIRE_MESSAGE(own.failure == Failure::none, own.detail);
    CHECK(own.from_preview);
    CHECK(near(own.image, 8, 8, kRed));
    CHECK(near(load(dir.path / "own.avif", 64).image, 8, 8, kStored));
}

TEST_CASE("heif: HDR, as the nclx says, is left as it is though there is a profile") {
    constexpr Colour kStored{234, 51, 35, 255};
    const TempDir dir;
    std::string bytes = bytes_of(kData / "p3-preview.avif");
    const std::size_t at = bytes.find("nclx");  // then two bytes of primaries, two of the curve
    REQUIRE(at != std::string::npos);
    REQUIRE(bytes.at(at + 7) == 13);
    CHECK(near(load(kData / "p3-preview.avif", 64).image, 8, 8, kRed));
    for (const char curve : {char{16}, char{18}}) {  // PQ, HLG
        CAPTURE(int{curve});
        bytes.at(at + 7) = curve;
        dir.write("hdr.avif", bytes);
        for (const std::uint32_t side : {64U, 16U}) {
            CAPTURE(side);
            const picture::Loaded loaded = load(dir.path / "hdr.avif", side);
            REQUIRE_MESSAGE(loaded.failure == Failure::none, loaded.detail);
            CHECK(loaded.from_preview == (side == 16));
            CHECK(near(loaded.image, 8, 8, kStored));
        }
    }
}

TEST_CASE("heif: broken files fail with their reason") {
    const bool hevc = !no_hevc();
    const TempDir dir;
    const fs::path broken = dir.path / "broken.heic";
    for (const char* name : {"truncated.avif", "truncated.heic"}) {
        CAPTURE(name);
        if (hevc || fs::path{name}.extension() == ".avif") {
            CHECK(load(kData / name).failure == Failure::damaged);
        }
    }
    dir.write("broken.heic", "");
    CHECK(load(broken).failure == Failure::damaged);
    CHECK(load(kData / "blocks.png").failure != Failure::none);
    // Cut short anywhere: never a crash, and never pixels that are not there.
    for (const char* name : {"blocks.avif", "shot.heic"}) {
        const std::string whole = bytes_of(kData / name);
        for (std::size_t length = 1; length < whole.size(); length += 7) {
            dir.write("broken.heic", whole.substr(0, length));
            const picture::Loaded loaded = load(broken);
            CHECK((loaded.failure == Failure::none) == !loaded.image.empty());
        }
    }
}

TEST_CASE("heif: a picture over the pixel limit is refused before it is decoded") {
    const TempDir dir;
    std::string bytes = bytes_of(kData / "blocks.avif");
    // The size the file says ("ispe": version and flags, width, height), 20000 x 20000.
    const std::size_t size = bytes.find("ispe");
    REQUIRE(size != std::string::npos);
    bytes.replace(size + 8, 8, std::string_view{"\0\0\x4e\x20\0\0\x4e\x20", 8});
    dir.write("huge.avif", bytes);
    CHECK(load(dir.path / "huge.avif").failure == Failure::too_large);
}

TEST_CASE("heif: the caged engine makes the same pictures as this process") {
    // Its cage allows HEVC worker threads while keeping the rest of the sandbox in force.
    isolate::Helpers helpers{caged()};
    for (const char* name :
         {"blocks.avif", "shot.heic", "grid.heic", "truncated.avif", "truncated.heic"}) {
        CAPTURE(name);
        const picture::Loaded there = helpers.load(request(kData / name));
        const picture::Loaded here = load(kData / name);
        CHECK(there.failure == here.failure);
        CHECK(there.detail == here.detail);
        CHECK(there.full_width == here.full_width);
        CHECK(there.image.rgba == here.image.rgba);
    }
    CHECK(helpers.photo_info(kData / "shot.heic").camera == "OM-1");
    CHECK(helpers.running() == 1);
}

TEST_CASE("heif: caged HEIC decoding matches single-threaded pixels for grid and single-piece") {
    isolate::Helpers helpers{caged()};
    for (const char* name : {"grid.heic", "shot.heic"}) {
        CAPTURE(name);
        picture::LoadRequest single_request = request(kData / name);
        picture::LoadRequest parallel_request = single_request;
        parallel_request.jumps_queue = true;
        const picture::Loaded single_loaded = helpers.load(single_request);
        const picture::Loaded parallel_loaded = helpers.load(parallel_request);
        const picture::Loaded direct = load(kData / name);
        CHECK(parallel_loaded.failure == single_loaded.failure);
        CHECK(parallel_loaded.full_width == single_loaded.full_width);
        CHECK(parallel_loaded.full_height == single_loaded.full_height);
        CHECK(parallel_loaded.image.width == single_loaded.image.width);
        CHECK(parallel_loaded.image.height == single_loaded.image.height);
        CHECK(parallel_loaded.image.rgba == single_loaded.image.rgba);
        CHECK(parallel_loaded.image.rgba == direct.image.rgba);
    }
}

TEST_CASE("heif: without a decoder, the failure says which one is missing") {
    const TempDir empty;
    const PluginPath nowhere{empty.path.c_str()};
    isolate::Helpers helpers{caged()};
    // Either built into libheif (Void, Arch) or missing now.
    const Failure avif = helpers.load(request(kData / "blocks.avif")).failure;
    CHECK((avif == Failure::none || avif == Failure::no_av1_decoder));
    const Failure heic = helpers.load(request(kData / "shot.heic")).failure;
    CHECK((heic == Failure::none || heic == Failure::no_hevc_decoder));
}

TEST_CASE("heif: plugins are never looked for in the working directory") {
    const char* const* const known = heif_get_plugin_directories();
    std::string relative;  // an empty one, then libheif's own as seen from here
    for (const char* const* each = known; *each != nullptr; ++each) {
        relative += ":" + fs::path{*each}.lexically_relative(fs::current_path()).string();
    }
    heif_free_plugin_directories(known);
    const auto failures = [](const char* path) {
        const PluginPath plugins{path};
        isolate::Helpers helpers{caged()};
        return std::pair{helpers.load(request(kData / "blocks.avif")).failure,
                         helpers.load(request(kData / "shot.heic")).failure};
    };
    const TempDir empty;
    CHECK(failures(relative.c_str()) == failures(empty.path.c_str()));
}
