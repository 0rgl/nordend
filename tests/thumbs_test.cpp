#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include <doctest/doctest.h>

#include "nordend/formats/image/load.hpp"
#include "nordend/picture/load.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/thumbs/md5.hpp"
#include "temp_dir.hpp"

namespace thumbs = nordend::thumbs;
namespace fs = std::filesystem;
using nordend::test::TempDir;

namespace {

const fs::path kData = fs::path{NORDEND_TEST_DATA} / "image";

int mode_of(const fs::path& path) {
    struct stat info{};
    REQUIRE(::stat(path.c_str(), &info) == 0);
    return static_cast<int>(info.st_mode & 0777);
}

fs::path fail_marker(const fs::path& root, const fs::path& file) {
    return root / "fail" / "nordend-test" / (thumbs::md5_hex(thumbs::file_uri(file)) + ".png");
}

// What the fail marker of file says about why it failed; empty when it says nothing.
std::string marker_failure(const fs::path& marker) {
    std::ifstream in{marker, std::ios::binary};
    const std::vector<std::uint8_t> png{std::istreambuf_iterator<char>{in},
                                        std::istreambuf_iterator<char>{}};
    for (const auto& [key, value] : nordend::picture::png_text(png)) {
        if (key == "X-Nordend::Failure") {
            return value;
        }
    }
    return {};
}

// The formats' own loader, as tests/main.cpp sets it, put back when it goes.
struct LoaderBack {
    LoaderBack() = default;
    LoaderBack(const LoaderBack&) = delete;
    LoaderBack& operator=(const LoaderBack&) = delete;
    LoaderBack(LoaderBack&&) = delete;
    LoaderBack& operator=(LoaderBack&&) = delete;

    ~LoaderBack() {
        nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
            return nordend::formats::image::load(request);
        });
    }
};

}  // namespace

TEST_CASE("thumbs: MD5 of the RFC 1321 test suite") {
    CHECK(thumbs::md5_hex("") == "d41d8cd98f00b204e9800998ecf8427e");
    CHECK(thumbs::md5_hex("a") == "0cc175b9c0f1b6a831c399e269772661");
    CHECK(thumbs::md5_hex("abc") == "900150983cd24fb0d6963f7d28e17f72");
    CHECK(thumbs::md5_hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0");
    CHECK(thumbs::md5_hex("abcdefghijklmnopqrstuvwxyz") == "c3fcd3d76192e4007dfb496cca67e13b");
    CHECK(
        thumbs::md5_hex("12345678901234567890123456789012345678901234567890123456789012345678901234"
                        "567890") == "57edf4a22be3c955ac49da2e2107b67a");
}

TEST_CASE("thumbs: file URIs are escaped exactly as GLib does") {
    // Expected values from `gio info` (GLib's g_filename_to_uri).
    CHECK(thumbs::file_uri("/d/plain.jpg") == "file:///d/plain.jpg");
    CHECK(thumbs::file_uri("/d/spa ce.jpg") == "file:///d/spa%20ce.jpg");
    CHECK(thumbs::file_uri("/d/semi;colon.jpg") == "file:///d/semi%3Bcolon.jpg");
    CHECK(thumbs::file_uri("/d/excl!amp&'()*+,=:@$~_-.jpg") ==
          "file:///d/excl!amp&'()*+,=:@$~_-.jpg");
    CHECK(thumbs::file_uri("/d/pct%hash#q?.jpg") == "file:///d/pct%25hash%23q%3F.jpg");
    CHECK(thumbs::file_uri("/d/accent\xc3\xb2\xe2\x82\xac.jpg") ==
          "file:///d/accent%C3%B2%E2%82%AC.jpg");
    CHECK(thumbs::file_uri("/d/brack[et]{x}^|`\"<>.jpg") ==
          "file:///d/brack%5Bet%5D%7Bx%7D%5E%7C%60%22%3C%3E.jpg");
    // The spec's own example: the thumbnail name is the MD5 of the URI.
    CHECK(thumbs::md5_hex("file:///home/jens/photos/me.png") == "c6ee772d9e49320e97ec29a7eb5b1697");
}

TEST_CASE("thumbs: sizes") {
    CHECK(thumbs::size_for(1) == thumbs::Size::normal);
    CHECK(thumbs::size_for(128) == thumbs::Size::normal);
    CHECK(thumbs::size_for(129) == thumbs::Size::large);
    CHECK(thumbs::size_for(384) == thumbs::Size::x_large);
    CHECK(thumbs::size_for(5000) == thumbs::Size::xx_large);
    CHECK(thumbs::directory_name(thumbs::Size::x_large) == "x-large");
}

TEST_CASE("thumbs: made once, then read from the cache until the file changes") {
    TempDir dir;
    const fs::path photo = dir.path / "photo one.jpg";
    fs::copy_file(kData / "with-thumbnail.jpg", photo);
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};

    // 480x320 with a 192x128 EXIF thumbnail: enough for 128, so the thumbnail comes from it,
    // scaled to fit, then turned upright (orientation 6).
    const thumbs::Thumbnail made = cache.get(photo, thumbs::Size::normal);
    REQUIRE(made.source == thumbs::Source::preview);
    CHECK(made.image.width == 85);
    CHECK(made.image.height == 128);
    const fs::path stored = cache.path_for(photo, thumbs::Size::normal);
    CHECK(stored ==
          dir.path / "thumbnails" / "normal" / (thumbs::md5_hex(thumbs::file_uri(photo)) + ".png"));
    REQUIRE(fs::exists(stored));
    CHECK(mode_of(stored) == 0600);
    CHECK(mode_of(stored.parent_path()) == 0700);
    CHECK(mode_of(dir.path / "thumbnails") == 0700);

    const thumbs::Thumbnail cached = cache.get(photo, thumbs::Size::normal);
    CHECK(cached.source == thumbs::Source::cache);
    CHECK(cached.image.rgba == made.image.rgba);

    // Changed: the stored one no longer matches its Thumb::MTime.
    fs::last_write_time(photo, fs::last_write_time(photo) + std::chrono::seconds{10});
    CHECK(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::preview);
    CHECK(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::cache);

    // At 256 the embedded 192x128 is too small: the whole image, upright.
    const thumbs::Thumbnail large = cache.get(photo, thumbs::Size::large);
    CHECK(large.source == thumbs::Source::decoded);
    CHECK(large.image.width == 171);
    CHECK(large.image.height == 256);
}

TEST_CASE("thumbs: a failure is remembered until the file changes, make() tries again") {
    TempDir dir;
    const fs::path broken = dir.path / "broken.jpg";
    fs::copy_file(kData / "truncated.jpg", broken);
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};

    const thumbs::Thumbnail first = cache.get(broken, thumbs::Size::large);
    CHECK(first.source == thumbs::Source::failed);
    CHECK(first.image.empty());
    CHECK(marker_failure(fail_marker(dir.path / "thumbnails", broken)) == "damaged");
    CHECK(cache.get(broken, thumbs::Size::large).error == "failed before, and unchanged since");
    CHECK(cache.make(broken, thumbs::Size::large).error != "failed before, and unchanged since");

    // Fixed: a good image under the same name.
    fs::copy_file(kData / "blocks.jpg", broken, fs::copy_options::overwrite_existing);
    fs::last_write_time(broken, fs::last_write_time(broken) + std::chrono::seconds{10});
    CHECK(cache.get(broken, thumbs::Size::large).source == thumbs::Source::decoded);

    CHECK(cache.get(dir.path / "missing.jpg", thumbs::Size::large).source ==
          thumbs::Source::failed);
}

TEST_CASE("thumbs: a failure that passes is not remembered: the next get() tries again") {
    TempDir dir;
    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "blocks.jpg", photo);
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};
    const LoaderBack back;
    // A helper that took too long once, then answers.
    std::atomic<int> asked{0};
    nordend::picture::set_loader([&asked](const nordend::picture::LoadRequest& request) {
        if (asked++ == 0) {
            nordend::picture::Loaded late;
            late.failure = nordend::picture::Failure::unavailable;
            late.detail = "the preview helper took longer than 3000 ms";
            return late;
        }
        return nordend::formats::image::load(request);
    });
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::failed);
    CHECK_FALSE(fs::exists(fail_marker(dir.path / "thumbnails", photo)));
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::decoded);
    CHECK(asked == 2);
}

TEST_CASE("thumbs: a file that cannot be read is not remembered, and comes once it can be") {
    if (::geteuid() == 0) {
        MESSAGE("root reads every file: skipped");
        return;
    }
    TempDir dir;
    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "blocks.jpg", photo);
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};
    REQUIRE(cache.get(photo, thumbs::Size::large).source == thumbs::Source::decoded);
    // chmod leaves the modification time as it was: the thumbnail made before still matches it.
    fs::permissions(photo, fs::perms::none);
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::failed);
    CHECK_FALSE(fs::exists(fail_marker(dir.path / "thumbnails", photo)));
    fs::permissions(photo, fs::perms::owner_read | fs::perms::owner_write);
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::cache);
}

TEST_CASE("thumbs: a fail marker that says no reason (an older Nordend's) is tried once more") {
    TempDir dir;
    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "blocks.jpg", photo);
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};
    struct stat info{};
    REQUIRE(::stat(photo.c_str(), &info) == 0);
    const auto old_marker = [&](const fs::path& file) {
        const nordend::picture::Image blank{.width = 1, .height = 1, .rgba = {0, 0, 0, 0}};
        const std::vector<std::uint8_t> png =
            nordend::picture::encode_png(blank, {{"Thumb::URI", thumbs::file_uri(file)},
                                                 {"Thumb::MTime", std::to_string(info.st_mtime)},
                                                 {"Software", "Nordend"}});
        fs::create_directories(fail_marker(root, file).parent_path());
        std::ofstream{fail_marker(root, file), std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };
    old_marker(photo);
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::decoded);

    // A damaged file behind an old marker: tried, and its new marker says why.
    const fs::path broken = dir.path / "broken.jpg";
    fs::copy_file(kData / "truncated.jpg", broken);
    REQUIRE(::stat(broken.c_str(), &info) == 0);
    old_marker(broken);
    CHECK(cache.get(broken, thumbs::Size::large).error != "failed before, and unchanged since");
    CHECK(marker_failure(fail_marker(root, broken)) == "damaged");
    CHECK(cache.get(broken, thumbs::Size::large).error == "failed before, and unchanged since");
}

TEST_CASE("thumbs: a picture stopped while it is made stores nothing, not even a failure") {
    TempDir dir;
    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "blocks.jpg", photo);
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};
    const LoaderBack back;
    // As the helpers do: a stop asked for ends the picture as "unavailable".
    nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
        if (request.stopped && request.stopped()) {
            nordend::picture::Loaded stopped;
            stopped.failure = nordend::picture::Failure::unavailable;
            stopped.detail = "stopped";
            return stopped;
        }
        return nordend::formats::image::load(request);
    });
    const thumbs::Thumbnail stopped = cache.get(photo, thumbs::Size::large, [] { return true; });
    CHECK(stopped.source == thumbs::Source::failed);
    CHECK(stopped.error == "stopped");
    CHECK_FALSE(fs::exists(root / "fail"));
    CHECK_FALSE(fs::exists(cache.path_for(photo, thumbs::Size::large)));
    // Asked again, not stopped: made, as if never asked before.
    CHECK(cache.get(photo, thumbs::Size::large).source == thumbs::Source::decoded);
}

TEST_CASE("thumbs: the cache never thumbnails its own files") {
    TempDir dir;
    const thumbs::Cache cache{dir.path / "thumbnails", "nordend-test"};
    const fs::path photo = dir.path / "a.png";
    fs::copy_file(kData / "blocks.png", photo);
    REQUIRE(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::decoded);
    const thumbs::Thumbnail own =
        cache.get(cache.path_for(photo, thumbs::Size::normal), thumbs::Size::normal);
    CHECK(own.source == thumbs::Source::failed);
}

namespace {

// A thumbnail of file in folder (under root), as any app writes one.
fs::path put_thumbnail(const fs::path& folder, const fs::path& file) {
    fs::create_directories(folder);
    const fs::path png = folder / (thumbs::md5_hex(thumbs::file_uri(file)) + ".png");
    const std::vector<std::uint8_t> data = nordend::picture::encode_png(
        {.width = 1, .height = 1, .rgba = {0, 0, 0, 255}},
        {{"Software", "Some viewer"}, {"Thumb::URI", thumbs::file_uri(file)}});
    std::ofstream{png, std::ios::binary}.write(
        reinterpret_cast<const char*>(data.data()),  // NOLINT: bytes to chars
        static_cast<std::streamsize>(data.size()));
    return png;
}

}  // namespace

TEST_CASE("thumbs: forget() takes every size and every Nordend's marker, not other apps'") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};
    const fs::path gone = dir.path / "photos" / "a b.jpg";
    const fs::path kept = dir.path / "photos" / "c.jpg";
    std::vector<fs::path> forgotten;
    for (const char* folder :
         {"normal", "large", "x-large", "xx-large", "fail/nordend-test", "fail/nordend-0.10.1"}) {
        forgotten.push_back(put_thumbnail(root / folder, gone));
    }
    const fs::path theirs = put_thumbnail(root / "fail" / "gnome-thumbnail-factory", gone);
    const fs::path other = put_thumbnail(root / "normal", kept);

    const std::vector<fs::path> files{gone};
    cache.forget(files);
    for (const fs::path& png : forgotten) {
        CHECK_FALSE(fs::exists(png));
    }
    CHECK(fs::exists(theirs));
    CHECK(fs::exists(other));
}

TEST_CASE("thumbs: forget_inside() takes what was in a folder, found by Thumb::URI") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};
    const fs::path trip = dir.path / "Trip";
    const fs::path in_trip = put_thumbnail(root / "large", trip / "P1.ORF");
    const fs::path deeper = put_thumbnail(root / "normal", trip / "day 2" / "P2.ORF");
    const fs::path marker = put_thumbnail(root / "fail" / "nordend-test", trip / "broken.jpg");
    const fs::path theirs = put_thumbnail(root / "fail" / "gnome-thumbnail-factory", trip / "x");
    const fs::path sibling = put_thumbnail(root / "normal", dir.path / "Trip 2" / "P3.ORF");
    const fs::path itself = put_thumbnail(root / "normal", trip);
    std::ofstream{root / "normal" / "notes.txt"} << "not a thumbnail";
    std::ofstream{root / "normal" / "broken.png"} << "\x89PNG\r\n\x1a\n";
    REQUIRE(::mkfifo((root / "normal" / "pipe.png").c_str(), 0600) == 0);  // never opened to wait

    const std::vector<fs::path> folders{trip};
    cache.forget_inside(folders);
    CHECK_FALSE(fs::exists(in_trip));
    CHECK_FALSE(fs::exists(deeper));
    CHECK_FALSE(fs::exists(marker));
    CHECK(fs::exists(theirs));
    CHECK(fs::exists(sibling));  // "Trip 2" only starts like "Trip"
    CHECK(fs::exists(itself));   // the folder's own: forget() takes it
    CHECK(fs::exists(root / "normal" / "notes.txt"));
    CHECK(fs::exists(root / "normal" / "broken.png"));
}

TEST_CASE("thumbs: a skipped folder's files get thumbnails, and the cache never sees them") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    thumbs::Cache cache{root, "nordend-test"};
    const fs::path vault = dir.path / "Vault";
    fs::create_directories(vault / "deeper");
    fs::create_directories(dir.path / "Vault 2");
    const fs::path photo = vault / "deeper" / "a.png";
    const fs::path broken = vault / "b.png";
    const fs::path beside = dir.path / "Vault 2" / "c.png";
    fs::copy_file(kData / "blocks.png", photo);
    fs::copy_file(kData / "blocks.png", beside);
    std::ofstream{broken} << "not a picture";
    REQUIRE(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::decoded);
    REQUIRE(fs::exists(cache.path_for(photo, thumbs::Size::normal)));  // made before the skip

    const std::vector<fs::path> skipped{vault.string() + "/"};
    cache.set_skipped(skipped);
    CHECK(cache.skipped(photo));
    CHECK_FALSE(cache.skipped(beside));
    CHECK_FALSE(cache.skipped(vault));
    CHECK(cache.skipped(dir.path / "Vault/./deeper//a.png"));
    fs::create_directory_symlink(vault, dir.path / "Link");
    CHECK(cache.skipped(dir.path / "Link" / "deeper" / "a.png"));  // through a link
    // Made each time, even with a valid one in the cache; nothing written, failures included.
    CHECK(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::decoded);
    CHECK(cache.make(photo, thumbs::Size::large).source == thumbs::Source::decoded);
    CHECK_FALSE(fs::exists(cache.path_for(photo, thumbs::Size::large)));
    CHECK(cache.get(broken, thumbs::Size::normal).source == thumbs::Source::failed);
    CHECK_FALSE(fs::exists(fail_marker(root, broken)));
    CHECK(cache.get(beside, thumbs::Size::normal).source == thumbs::Source::decoded);
    CHECK(fs::exists(cache.path_for(beside, thumbs::Size::normal)));

    // Followed live: the cache is used again once the folder is no longer skipped.
    cache.set_skipped({});
    CHECK(cache.get(photo, thumbs::Size::normal).source == thumbs::Source::cache);
}

TEST_CASE("thumbs: original dimensions are stored, read, and validated") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};

    // Fresh thumbnail stores Thumb::Image::Width and Height and returns them on both make and hit.
    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "with-thumbnail.jpg", photo);
    const thumbs::Thumbnail made = cache.get(photo, thumbs::Size::large);
    REQUIRE(made.source == thumbs::Source::decoded);
    CHECK(made.full_width == 320);
    CHECK(made.full_height == 480);

    const fs::path png_path = cache.path_for(photo, thumbs::Size::large);
    {
        std::ifstream in{png_path, std::ios::binary};
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
        std::string stored_w;
        std::string stored_h;
        for (const auto& [key, value] : nordend::picture::png_text(bytes)) {
            if (key == "Thumb::Image::Width") {
                stored_w = value;
            } else if (key == "Thumb::Image::Height") {
                stored_h = value;
            }
        }
        CHECK(stored_w == "320");
        CHECK(stored_h == "480");
    }

    const thumbs::Thumbnail cached = cache.get(photo, thumbs::Size::large);
    CHECK(cached.source == thumbs::Source::cache);
    CHECK(cached.full_width == 320);
    CHECK(cached.full_height == 480);

    const thumbs::Thumbnail remade = cache.make(photo, thumbs::Size::large);
    CHECK(remade.source == thumbs::Source::decoded);
    CHECK(remade.full_width == 320);
    CHECK(remade.full_height == 480);

    // Failure markers never store Thumb::Image::Width / Height.
    const fs::path broken = dir.path / "broken.jpg";
    fs::copy_file(kData / "truncated.jpg", broken);
    const thumbs::Thumbnail failed = cache.get(broken, thumbs::Size::large);
    CHECK(failed.source == thumbs::Source::failed);
    CHECK(failed.full_width == 0);
    CHECK(failed.full_height == 0);
    {
        std::ifstream in{fail_marker(root, broken), std::ios::binary};
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
        for (const auto& [key, value] : nordend::picture::png_text(bytes)) {
            CHECK(key != "Thumb::Image::Width");
            CHECK(key != "Thumb::Image::Height");
        }
    }

    // Loader returning 0 dimensions does not write the keys.
    {
        const LoaderBack back;
        nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
            nordend::picture::Loaded loaded = nordend::formats::image::load(request);
            loaded.full_width = 0;
            loaded.full_height = 0;
            return loaded;
        });
        const fs::path unknown = dir.path / "unknown.png";
        fs::copy_file(kData / "blocks.png", unknown);
        const thumbs::Thumbnail t = cache.get(unknown, thumbs::Size::large);
        CHECK(t.source == thumbs::Source::decoded);
        CHECK(t.full_width == 0);
        CHECK(t.full_height == 0);
        std::ifstream in{cache.path_for(unknown, thumbs::Size::large), std::ios::binary};
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
        for (const auto& [key, value] : nordend::picture::png_text(bytes)) {
            CHECK(key != "Thumb::Image::Width");
            CHECK(key != "Thumb::Image::Height");
        }
    }

    // Helper to write a foreign cached PNG (no Software: Nordend) with arbitrary text chunks.
    const auto write_foreign = [&](const fs::path& file, const nordend::picture::PngText& extra) {
        struct stat info{};
        REQUIRE(::stat(file.c_str(), &info) == 0);
        nordend::picture::PngText text{{"Thumb::URI", thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(info.st_mtime)},
                                       {"Software", "GNOME::ThumbnailFactory"}};
        text.insert(text.end(), extra.begin(), extra.end());
        const nordend::picture::Image img{
            .width = 4, .height = 4, .rgba = std::vector<std::uint8_t>(64, 255)};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache.path_for(file, thumbs::Size::large);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    const fs::path foreign = dir.path / "foreign.png";
    fs::copy_file(kData / "blocks.png", foreign);

    // Foreign PNG with valid Width and Height: read cleanly.
    write_foreign(foreign, {{"Thumb::Image::Width", "640"}, {"Thumb::Image::Height", "400"}});
    const thumbs::Thumbnail ok_foreign = cache.get(foreign, thumbs::Size::large);
    CHECK(ok_foreign.source == thumbs::Source::cache);
    CHECK(ok_foreign.full_width == 640);
    CHECK(ok_foreign.full_height == 400);

    // Foreign PNG without Width / Height keys -> 0, 0.
    write_foreign(foreign, {});
    const thumbs::Thumbnail no_keys = cache.get(foreign, thumbs::Size::large);
    CHECK(no_keys.source == thumbs::Source::cache);
    CHECK(no_keys.full_width == 0);
    CHECK(no_keys.full_height == 0);

    // Garbage, zero, negative, huge, or half-present values -> 0, 0.
    for (const nordend::picture::PngText& bad : {
             nordend::picture::PngText{{"Thumb::Image::Width", "abc"},
                                       {"Thumb::Image::Height", "400"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "0"},
                                       {"Thumb::Image::Height", "400"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "-10"},
                                       {"Thumb::Image::Height", "400"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "9999999"},
                                       {"Thumb::Image::Height", "400"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "640"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "640px"},
                                       {"Thumb::Image::Height", "400"}},
         }) {
        write_foreign(foreign, bad);
        const thumbs::Thumbnail got = cache.get(foreign, thumbs::Size::large);
        CHECK(got.source == thumbs::Source::cache);
        CHECK(got.full_width == 0);
        CHECK(got.full_height == 0);
    }

    // Raw with small embedded preview: stores X-Nordend::Image::Width/Height only when shown
    // differs from full, reads them back from cache, and drops invalid values to 0.
    {
        const LoaderBack back;
        nordend::picture::set_loader([](const nordend::picture::LoadRequest& request) {
            nordend::picture::Loaded loaded = nordend::formats::image::load(request);
            loaded.full_width = 6000;
            loaded.full_height = 4000;
            loaded.shown_width = 1616;
            loaded.shown_height = 1080;
            return loaded;
        });
        const fs::path raw = dir.path / "raw_small_preview.png";
        fs::copy_file(kData / "blocks.png", raw);

        const thumbs::Thumbnail made_raw = cache.get(raw, thumbs::Size::large);
        CHECK(made_raw.source == thumbs::Source::decoded);
        CHECK(made_raw.full_width == 6000);
        CHECK(made_raw.full_height == 4000);
        CHECK(made_raw.shown_width == 1616);
        CHECK(made_raw.shown_height == 1080);

        {
            std::ifstream in{cache.path_for(raw, thumbs::Size::large), std::ios::binary};
            const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                                  std::istreambuf_iterator<char>{}};
            std::string shown_w;
            std::string shown_h;
            for (const auto& [key, value] : nordend::picture::png_text(bytes)) {
                if (key == "X-Nordend::Image::Width") {
                    shown_w = value;
                } else if (key == "X-Nordend::Image::Height") {
                    shown_h = value;
                }
            }
            CHECK(shown_w == "1616");
            CHECK(shown_h == "1080");
        }

        const thumbs::Thumbnail cached_raw = cache.get(raw, thumbs::Size::large);
        CHECK(cached_raw.source == thumbs::Source::cache);
        CHECK(cached_raw.full_width == 6000);
        CHECK(cached_raw.full_height == 4000);
        CHECK(cached_raw.shown_width == 1616);
        CHECK(cached_raw.shown_height == 1080);
    }

    // Ordinary image (shown == full): X-Nordend::Image::Width/Height are omitted.
    {
        std::ifstream in{cache.path_for(photo, thumbs::Size::large), std::ios::binary};
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
        for (const auto& [key, value] : nordend::picture::png_text(bytes)) {
            CHECK(key != "X-Nordend::Image::Width");
            CHECK(key != "X-Nordend::Image::Height");
        }
        CHECK(cached.shown_width == 0);
        CHECK(cached.shown_height == 0);
    }

    // Invalid X-Nordend::Image values drop to 0 without disturbing valid Thumb::Image keys.
    for (const nordend::picture::PngText& bad : {
             nordend::picture::PngText{{"Thumb::Image::Width", "6000"},
                                       {"Thumb::Image::Height", "4000"},
                                       {"X-Nordend::Image::Width", "abc"},
                                       {"X-Nordend::Image::Height", "1080"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "6000"},
                                       {"Thumb::Image::Height", "4000"},
                                       {"X-Nordend::Image::Width", "0"},
                                       {"X-Nordend::Image::Height", "1080"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "6000"},
                                       {"Thumb::Image::Height", "4000"},
                                       {"X-Nordend::Image::Width", "9999999"},
                                       {"X-Nordend::Image::Height", "1080"}},
             nordend::picture::PngText{{"Thumb::Image::Width", "6000"},
                                       {"Thumb::Image::Height", "4000"},
                                       {"X-Nordend::Image::Width", "1616"}},
         }) {
        write_foreign(foreign, bad);
        const thumbs::Thumbnail got = cache.get(foreign, thumbs::Size::large);
        CHECK(got.source == thumbs::Source::cache);
        CHECK(got.full_width == 6000);
        CHECK(got.full_height == 4000);
        CHECK(got.shown_width == 0);
        CHECK(got.shown_height == 0);
    }
}

TEST_CASE("thumbs: Nordend version stamp regenerates pre-0.16.6 dimensionless large+ thumbnails") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};

    const auto read_text = [](const fs::path& png_path) {
        std::ifstream in{png_path, std::ios::binary};
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
        return nordend::picture::png_text(bytes);
    };
    const auto chunk_value = [](const nordend::picture::PngText& text,
                                std::string_view wanted) -> std::string {
        for (const auto& [key, value] : text) {
            if (key == wanted) {
                return value;
            }
        }
        return {};
    };
    const auto write_raw_thumb = [&](const fs::path& file, const nordend::picture::PngText& extra,
                                     thumbs::Size size = thumbs::Size::large) {
        struct stat info{};
        REQUIRE(::stat(file.c_str(), &info) == 0);
        nordend::picture::PngText text{{"Thumb::URI", thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(info.st_mtime)}};
        text.insert(text.end(), extra.begin(), extra.end());
        const nordend::picture::Image stub{
            .width = 4, .height = 4, .rgba = std::vector<std::uint8_t>(64, 255)};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(stub, text);
        const fs::path target = cache.path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    // New thumbnail gets X-Nordend::Thumb::Version = 2; failure markers do not.
    const fs::path fresh = dir.path / "fresh.jpg";
    fs::copy_file(kData / "with-thumbnail.jpg", fresh);
    const thumbs::Thumbnail made = cache.get(fresh, thumbs::Size::large);
    REQUIRE(made.source == thumbs::Source::decoded);
    const nordend::picture::PngText fresh_text =
        read_text(cache.path_for(fresh, thumbs::Size::large));
    CHECK(chunk_value(fresh_text, "X-Nordend::Thumb::Version") == "2");
    CHECK(chunk_value(fresh_text, "Thumb::Image::Width") == "320");
    CHECK(chunk_value(fresh_text, "Thumb::Image::Height") == "480");

    const fs::path broken = dir.path / "broken.jpg";
    fs::copy_file(kData / "truncated.jpg", broken);
    REQUIRE(cache.get(broken, thumbs::Size::large).source == thumbs::Source::failed);
    CHECK(chunk_value(read_text(fail_marker(root, broken)), "X-Nordend::Thumb::Version").empty());

    // Pre-0.16.6 Nordend thumbnail (Software=Nordend, no version, no dimensions): regenerated once
    // at large+, while the same dimensionless thumbnail in normal is reused from cache as-is.
    const fs::path legacy_ours = dir.path / "legacy_ours.jpg";
    fs::copy_file(kData / "with-thumbnail.jpg", legacy_ours);
    write_raw_thumb(legacy_ours, {{"Software", "Nordend"}}, thumbs::Size::large);
    write_raw_thumb(legacy_ours, {{"Software", "Nordend"}}, thumbs::Size::normal);

    const thumbs::Thumbnail normal_cached = cache.get(legacy_ours, thumbs::Size::normal);
    CHECK(normal_cached.source == thumbs::Source::cache);
    CHECK(normal_cached.image.width == 4);
    CHECK(normal_cached.full_width == 0);
    CHECK(normal_cached.full_height == 0);

    const thumbs::Thumbnail rebuilt = cache.get(legacy_ours, thumbs::Size::large);
    CHECK(rebuilt.source == thumbs::Source::decoded);
    CHECK(rebuilt.full_width == 320);
    CHECK(rebuilt.full_height == 480);
    const nordend::picture::PngText rebuilt_text =
        read_text(cache.path_for(legacy_ours, thumbs::Size::large));
    CHECK(chunk_value(rebuilt_text, "X-Nordend::Thumb::Version") == "2");
    CHECK(chunk_value(rebuilt_text, "Thumb::Image::Width") == "320");
    CHECK(chunk_value(rebuilt_text, "Thumb::Image::Height") == "480");

    const thumbs::Thumbnail second = cache.get(legacy_ours, thumbs::Size::large);
    CHECK(second.source == thumbs::Source::cache);
    CHECK(second.full_width == 320);
    CHECK(second.full_height == 480);

    // 0.16.6 Nordend thumbnail with dimension keys (full or shown) and without version stamp is
    // reused from cache without regeneration.
    for (const nordend::picture::PngText& with_dims : {
             nordend::picture::PngText{{"Software", "Nordend"},
                                       {"Thumb::Image::Width", "320"},
                                       {"Thumb::Image::Height", "480"}},
             nordend::picture::PngText{{"Software", "Nordend"},
                                       {"X-Nordend::Image::Width", "300"},
                                       {"X-Nordend::Image::Height", "200"}},
         }) {
        const fs::path v0166 = dir.path / "from_0166.jpg";
        fs::copy_file(kData / "with-thumbnail.jpg", v0166, fs::copy_options::overwrite_existing);
        write_raw_thumb(v0166, with_dims, thumbs::Size::large);
        const thumbs::Thumbnail kept = cache.get(v0166, thumbs::Size::large);
        CHECK(kept.source == thumbs::Source::cache);
        CHECK(kept.image.width == 4);
    }

    // Foreign thumbnails (other Software or no Software) without version or dimension keys are
    // kept as cached and never regenerated.
    for (const nordend::picture::PngText& foreign_meta : {
             nordend::picture::PngText{{"Software", "GNOME::ThumbnailFactory"}},
             nordend::picture::PngText{},
         }) {
        const fs::path other = dir.path / "other.png";
        fs::copy_file(kData / "blocks.png", other, fs::copy_options::overwrite_existing);
        write_raw_thumb(other, foreign_meta);
        const thumbs::Thumbnail got = cache.get(other, thumbs::Size::large);
        CHECK(got.source == thumbs::Source::cache);
        CHECK(got.image.width == 4);
        CHECK(got.full_width == 0);
        CHECK(got.full_height == 0);
    }

    // A Nordend thumbnail whose loader returned 0x0 still carries X-Nordend::Thumb::Version = 2
    // and is reused from cache on subsequent calls without regenerating in a loop.
    {
        const LoaderBack back;
        std::atomic<int> calls{0};
        nordend::picture::set_loader([&calls](const nordend::picture::LoadRequest& request) {
            ++calls;
            nordend::picture::Loaded loaded = nordend::formats::image::load(request);
            loaded.full_width = 0;
            loaded.full_height = 0;
            loaded.shown_width = 0;
            loaded.shown_height = 0;
            return loaded;
        });
        const fs::path nodims = dir.path / "nodims_stamped.png";
        fs::copy_file(kData / "blocks.png", nodims);
        const thumbs::Thumbnail first = cache.get(nodims, thumbs::Size::large);
        CHECK(first.source == thumbs::Source::decoded);
        CHECK(calls == 1);
        const nordend::picture::PngText stamped_text =
            read_text(cache.path_for(nodims, thumbs::Size::large));
        CHECK(chunk_value(stamped_text, "X-Nordend::Thumb::Version") == "2");
        CHECK(chunk_value(stamped_text, "Thumb::Image::Width").empty());

        const thumbs::Thumbnail cached_again = cache.get(nodims, thumbs::Size::large);
        CHECK(cached_again.source == thumbs::Source::cache);
        CHECK(calls == 1);
    }
}

TEST_CASE("thumbs: lookup() reads valid cached PNGs with size fallback and never writes") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    thumbs::Cache cache{root, "nordend-test"};
    const LoaderBack back;
    std::atomic<int> loader_calls{0};
    nordend::picture::set_loader([&loader_calls](const nordend::picture::LoadRequest& request) {
        ++loader_calls;
        return nordend::formats::image::load(request);
    });

    const auto tree_snapshot = [](const fs::path& base) {
        std::vector<std::string> entries;
        if (!fs::exists(base)) {
            return entries;
        }
        for (const fs::directory_entry& item : fs::recursive_directory_iterator{base}) {
            std::string entry = item.path().lexically_relative(base).string();
            if (item.is_regular_file()) {
                entry += ":" + std::to_string(item.file_size());
            } else if (item.is_directory()) {
                entry += '/';
            }
            entries.push_back(std::move(entry));
        }
        std::ranges::sort(entries);
        return entries;
    };

    const auto write_cached = [&](const fs::path& file, thumbs::Size size, const std::string& uri,
                                  std::int64_t mtime, std::uint32_t width, std::uint32_t height,
                                  const nordend::picture::PngText& extra) {
        nordend::picture::PngText text{{"Thumb::URI", uri},
                                       {"Thumb::MTime", std::to_string(mtime)}};
        text.insert(text.end(), extra.begin(), extra.end());
        nordend::picture::Image img{.width = width, .height = height, .rgba = {}};
        img.rgba.assign(std::size_t{width} * height * 4, 200);
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache.path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    const fs::path clip = dir.path / "clip.mp4";
    std::ofstream{clip, std::ios::binary} << "not an image";
    struct stat clip_stat{};
    REQUIRE(::stat(clip.c_str(), &clip_stat) == 0);

    // Cache directory does not exist yet: lookup fails without creating anything.
    const thumbs::Thumbnail cold = cache.lookup(clip, thumbs::Size::large);
    CHECK(cold.source == thumbs::Source::failed);
    CHECK(cold.image.empty());
    CHECK_FALSE(fs::exists(root));

    // Missing source file: fails and writes nothing.
    CHECK(cache.lookup(dir.path / "missing.mp4", thumbs::Size::large).source ==
          thumbs::Source::failed);
    CHECK_FALSE(fs::exists(root));

    // Valid hit at requested size with original dimensions.
    write_cached(clip, thumbs::Size::large, thumbs::file_uri(clip), clip_stat.st_mtime, 256, 144,
                 {{"Software", "GNOME::ThumbnailFactory"},
                  {"Thumb::Image::Width", "1920"},
                  {"Thumb::Image::Height", "1080"}});
    const std::vector<std::string> before_hits = tree_snapshot(root);
    const thumbs::Thumbnail hit = cache.lookup(clip, thumbs::Size::large);
    CHECK(hit.source == thumbs::Source::cache);
    CHECK(hit.size == thumbs::Size::large);
    CHECK(hit.image.width == 256);
    CHECK(hit.image.height == 144);
    CHECK(hit.full_width == 1920);
    CHECK(hit.full_height == 1080);

    // Wrong URI: rejected.
    const fs::path bad_uri = dir.path / "bad_uri.mp4";
    std::ofstream{bad_uri, std::ios::binary} << "video";
    struct stat bad_uri_stat{};
    REQUIRE(::stat(bad_uri.c_str(), &bad_uri_stat) == 0);
    write_cached(bad_uri, thumbs::Size::large, thumbs::file_uri(clip), bad_uri_stat.st_mtime, 256,
                 144, {{"Software", "other-app"}});
    CHECK(cache.lookup(bad_uri, thumbs::Size::large).source == thumbs::Source::failed);

    // Wrong MTime (including normal): rejected.
    const fs::path bad_mtime = dir.path / "bad_mtime.mp4";
    std::ofstream{bad_mtime, std::ios::binary} << "video";
    struct stat bad_mtime_stat{};
    REQUIRE(::stat(bad_mtime.c_str(), &bad_mtime_stat) == 0);
    write_cached(bad_mtime, thumbs::Size::normal, thumbs::file_uri(bad_mtime),
                 bad_mtime_stat.st_mtime - 5, 128, 72, {{"Software", "other-app"}});
    CHECK(cache.lookup(bad_mtime, thumbs::Size::normal).source == thumbs::Source::failed);

    // Stale pre-0.16.6 Nordend thumbnail without dimensions is rejected even at normal size.
    const fs::path stale_normal = dir.path / "stale_normal.mp4";
    std::ofstream{stale_normal, std::ios::binary} << "video";
    struct stat stale_stat{};
    REQUIRE(::stat(stale_normal.c_str(), &stale_stat) == 0);
    write_cached(stale_normal, thumbs::Size::normal, thumbs::file_uri(stale_normal),
                 stale_stat.st_mtime, 128, 72, {{"Software", "Nordend"}});
    CHECK(cache.lookup(stale_normal, thumbs::Size::normal).source == thumbs::Source::failed);

    // Size fallback: requested -> larger (closest upward) -> smaller (largest downward).
    const fs::path multi = dir.path / "multi.mkv";
    std::ofstream{multi, std::ios::binary} << "video";
    struct stat multi_stat{};
    REQUIRE(::stat(multi.c_str(), &multi_stat) == 0);
    write_cached(multi, thumbs::Size::normal, thumbs::file_uri(multi), multi_stat.st_mtime, 128, 72,
                 {{"Software", "other-app"}});
    write_cached(multi, thumbs::Size::x_large, thumbs::file_uri(multi), multi_stat.st_mtime, 512,
                 288, {{"Software", "GNOME::ThumbnailFactory"}});
    // Outdated large entry is skipped in favour of valid x-large.
    write_cached(multi, thumbs::Size::large, thumbs::file_uri(multi), multi_stat.st_mtime - 10, 256,
                 144, {{"Software", "other-app"}});

    const thumbs::Thumbnail from_large = cache.lookup(multi, thumbs::Size::large);
    CHECK(from_large.source == thumbs::Source::cache);
    CHECK(from_large.size == thumbs::Size::large);
    CHECK(from_large.image.width == 256);
    CHECK(from_large.image.height == 144);

    const thumbs::Thumbnail from_normal = cache.lookup(multi, thumbs::Size::normal);
    CHECK(from_normal.source == thumbs::Source::cache);
    CHECK(from_normal.size == thumbs::Size::normal);
    CHECK(from_normal.image.width == 128);

    const thumbs::Thumbnail from_xxl = cache.lookup(multi, thumbs::Size::xx_large);
    CHECK(from_xxl.source == thumbs::Source::cache);
    CHECK(from_xxl.size == thumbs::Size::x_large);
    CHECK(from_xxl.image.width == 512);

    // Fallback to smaller when only normal exists.
    const fs::path only_normal = dir.path / "small.mp4";
    std::ofstream{only_normal, std::ios::binary} << "video";
    struct stat small_stat{};
    REQUIRE(::stat(only_normal.c_str(), &small_stat) == 0);
    write_cached(only_normal, thumbs::Size::normal, thumbs::file_uri(only_normal),
                 small_stat.st_mtime, 128, 72, {{"Software", "other-app"}});
    const thumbs::Thumbnail smaller_hit = cache.lookup(only_normal, thumbs::Size::large);
    CHECK(smaller_hit.source == thumbs::Source::cache);
    CHECK(smaller_hit.size == thumbs::Size::normal);
    CHECK(smaller_hit.image.width == 128);

    // Skipped folder returns nothing even with a valid cached PNG.
    const fs::path vault = dir.path / "Vault";
    fs::create_directories(vault);
    const fs::path secret = vault / "secret.mp4";
    std::ofstream{secret, std::ios::binary} << "video";
    struct stat secret_stat{};
    REQUIRE(::stat(secret.c_str(), &secret_stat) == 0);
    write_cached(secret, thumbs::Size::large, thumbs::file_uri(secret), secret_stat.st_mtime, 256,
                 144, {{"Software", "other-app"}});

    const std::vector<std::string> snapshot_before = tree_snapshot(root);
    const std::vector<fs::path> skipped_folders{vault};
    cache.set_skipped(skipped_folders);
    CHECK(cache.lookup(secret, thumbs::Size::large).source == thumbs::Source::failed);
    cache.set_skipped({});
    CHECK(cache.lookup(secret, thumbs::Size::large).source == thumbs::Source::cache);

    // Unreadable file returns nothing (spec 6.1).
    if (::geteuid() != 0) {
        fs::permissions(clip, fs::perms::none);
        CHECK(cache.lookup(clip, thumbs::Size::large).source == thumbs::Source::failed);
        fs::permissions(clip, fs::perms::owner_read | fs::perms::owner_write);
        CHECK(cache.lookup(clip, thumbs::Size::large).source == thumbs::Source::cache);
    }

    // A file inside the cache root itself is never returned.
    CHECK(cache.lookup(cache.path_for(clip, thumbs::Size::large), thumbs::Size::large).source ==
          thumbs::Source::failed);

    // Lookup never generated thumbnails, never wrote to the cache, and never created fail/.
    CHECK(loader_calls == 0);
    CHECK_FALSE(fs::exists(root / "fail"));
    CHECK(tree_snapshot(root) == snapshot_before);
    CHECK(before_hits.size() == 2);
}

TEST_CASE("thumbs: cache reads ignore symlinks and FIFOs without blocking") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};

    // Symlink in cache pointing to a valid PNG file outside cache: neither lookup() nor get()
    // reads it from cache.
    const fs::path video = dir.path / "clip.mp4";
    std::ofstream{video, std::ios::binary} << "video";
    struct stat video_stat{};
    REQUIRE(::stat(video.c_str(), &video_stat) == 0);

    const fs::path real_png = dir.path / "target.png";
    {
        nordend::picture::Image img{.width = 4, .height = 4, .rgba = {}};
        img.rgba.assign(std::size_t{4} * 4 * 4, 200);
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(
            img, {{"Thumb::URI", thumbs::file_uri(video)},
                  {"Thumb::MTime", std::to_string(video_stat.st_mtime)},
                  {"Software", "GNOME::ThumbnailFactory"}});
        std::ofstream{real_png, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    }
    const fs::path video_cache_path = cache.path_for(video, thumbs::Size::large);
    fs::create_directories(video_cache_path.parent_path());
    fs::create_symlink(real_png, video_cache_path);
    CHECK(cache.lookup(video, thumbs::Size::large).source == thumbs::Source::failed);
    CHECK(fs::is_symlink(video_cache_path));

    // Same for get() on a real image: symlinked cache entry is ignored and image is decoded.
    const fs::path photo = dir.path / "photo.png";
    fs::copy_file(kData / "blocks.png", photo);
    struct stat photo_stat{};
    REQUIRE(::stat(photo.c_str(), &photo_stat) == 0);
    const fs::path photo_target = dir.path / "photo_target.png";
    {
        nordend::picture::Image img{.width = 4, .height = 4, .rgba = {}};
        img.rgba.assign(std::size_t{4} * 4 * 4, 150);
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(
            img, {{"Thumb::URI", thumbs::file_uri(photo)},
                  {"Thumb::MTime", std::to_string(photo_stat.st_mtime)},
                  {"Software", "GNOME::ThumbnailFactory"}});
        std::ofstream{photo_target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    }
    const fs::path photo_cache_path = cache.path_for(photo, thumbs::Size::large);
    fs::create_symlink(photo_target, photo_cache_path);
    const thumbs::Thumbnail got_photo = cache.get(photo, thumbs::Size::large);
    CHECK(got_photo.source == thumbs::Source::decoded);
    CHECK(got_photo.image.width == 48);
    CHECK(got_photo.image.height == 32);

    // FIFO placed at a thumbnail cache path must not block lookup() or get().
    const fs::path fifo_video = dir.path / "fifo.mp4";
    std::ofstream{fifo_video, std::ios::binary} << "video";
    const fs::path fifo_path = cache.path_for(fifo_video, thumbs::Size::large);
    REQUIRE(::mkfifo(fifo_path.c_str(), 0600) == 0);
    CHECK(cache.lookup(fifo_video, thumbs::Size::large).source == thumbs::Source::failed);
}

TEST_CASE("thumbs: cache rejects oversized PNGs and downscales larger fallback hits") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    const thumbs::Cache cache{root, "nordend-test"};

    const auto write_cached = [&](const fs::path& file, thumbs::Size size, std::uint32_t width,
                                  std::uint32_t height, const nordend::picture::PngText& extra) {
        struct stat st{};
        REQUIRE(::stat(file.c_str(), &st) == 0);
        nordend::picture::PngText text{{"Thumb::URI", thumbs::file_uri(file)},
                                       {"Thumb::MTime", std::to_string(st.st_mtime)},
                                       {"Software", "GNOME::ThumbnailFactory"}};
        text.insert(text.end(), extra.begin(), extra.end());
        nordend::picture::Image img{.width = width, .height = height, .rgba = {}};
        img.rgba.assign(std::size_t{width} * height * 4, 200);
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(img, text);
        const fs::path target = cache.path_for(file, size);
        fs::create_directories(target.parent_path());
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(png.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(png.size()));
    };

    // Header dimension parsing checks.
    {
        const nordend::picture::Image sample{
            .width = 128,
            .height = 72,
            .rgba = std::vector<std::uint8_t>(std::size_t{128} * 72 * 4, 100)};
        const std::vector<std::uint8_t> png = nordend::picture::encode_png(sample);
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        CHECK(nordend::picture::png_dimensions(png, width, height));
        CHECK(width == 128);
        CHECK(height == 72);
        CHECK_FALSE(
            nordend::picture::png_dimensions(std::vector<std::uint8_t>{1, 2, 3}, width, height));
        std::vector<std::uint8_t> zero_width = png;
        zero_width[16] = 0;
        zero_width[17] = 0;
        zero_width[18] = 0;
        zero_width[19] = 0;
        CHECK_FALSE(nordend::picture::png_dimensions(zero_width, width, height));
    }

    // Oversized PNG in normal/ (129x72 > 128) is rejected by lookup().
    const fs::path oversized_normal = dir.path / "oversized_normal.mp4";
    std::ofstream{oversized_normal, std::ios::binary} << "video";
    write_cached(oversized_normal, thumbs::Size::normal, 129, 72, {});
    CHECK(cache.lookup(oversized_normal, thumbs::Size::normal).source == thumbs::Source::failed);

    // Crafted 4096x4096 IHDR header (with valid chunk CRC) in normal/ is rejected before decoding
    // pixels.
    {
        const fs::path huge_header = dir.path / "huge_header.mp4";
        std::ofstream{huge_header, std::ios::binary} << "video";
        write_cached(huge_header, thumbs::Size::normal, 4, 4, {});
        const fs::path target = cache.path_for(huge_header, thumbs::Size::normal);
        std::ifstream in{target, std::ios::binary};
        std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{in},
                                        std::istreambuf_iterator<char>{}};
        REQUIRE(bytes.size() >= 33);
        bytes[16] = 0;
        bytes[17] = 0;
        bytes[18] = 0x10;  // 4096
        bytes[19] = 0;
        bytes[20] = 0;
        bytes[21] = 0;
        bytes[22] = 0x10;  // 4096
        bytes[23] = 0;
        // Recompute CRC over IHDR type ("IHDR", 4 bytes) and payload (13 bytes).
        const auto ihdr_crc = static_cast<std::uint32_t>(crc32(0, &bytes[12], 17));
        bytes[29] = static_cast<std::uint8_t>(ihdr_crc >> 24U);
        bytes[30] = static_cast<std::uint8_t>(ihdr_crc >> 16U);
        bytes[31] = static_cast<std::uint8_t>(ihdr_crc >> 8U);
        bytes[32] = static_cast<std::uint8_t>(ihdr_crc);
        std::uint32_t header_w = 0;
        std::uint32_t header_h = 0;
        CHECK(nordend::picture::png_dimensions(bytes, header_w, header_h));
        CHECK(header_w == 4096);
        CHECK(header_h == 4096);
        std::ofstream{target, std::ios::binary}.write(
            reinterpret_cast<const char*>(bytes.data()),  // NOLINT: bytes to chars
            static_cast<std::streamsize>(bytes.size()));
        CHECK(cache.lookup(huge_header, thumbs::Size::normal).source == thumbs::Source::failed);
    }

    // Oversized PNG in large/ (257x144 > 256) is rejected for both large and normal lookups.
    const fs::path oversized_large = dir.path / "oversized_large.mp4";
    std::ofstream{oversized_large, std::ios::binary} << "video";
    write_cached(oversized_large, thumbs::Size::large, 257, 144, {});
    CHECK(cache.lookup(oversized_large, thumbs::Size::large).source == thumbs::Source::failed);
    CHECK(cache.lookup(oversized_large, thumbs::Size::normal).source == thumbs::Source::failed);

    // Oversized cached PNGs in normal/ and large/ are ignored by get() and regenerated.
    const fs::path photo = dir.path / "photo.png";
    fs::copy_file(kData / "blocks.png", photo);
    write_cached(photo, thumbs::Size::normal, 200, 120, {});
    write_cached(photo, thumbs::Size::large, 300, 200, {});
    const thumbs::Thumbnail got_normal = cache.get(photo, thumbs::Size::normal);
    CHECK(got_normal.source == thumbs::Source::decoded);
    CHECK(got_normal.image.width == 48);
    CHECK(got_normal.image.height == 32);
    const thumbs::Thumbnail got_large = cache.get(photo, thumbs::Size::large);
    CHECK(got_large.source == thumbs::Source::decoded);
    CHECK(got_large.image.width == 48);
    CHECK(got_large.image.height == 32);

    // Oversized normal/ entry is skipped in favour of a valid large/ entry, which is downscaled.
    const fs::path fallback_valid = dir.path / "fallback_valid.mp4";
    std::ofstream{fallback_valid, std::ios::binary} << "video";
    write_cached(fallback_valid, thumbs::Size::normal, 200, 120, {});
    write_cached(fallback_valid, thumbs::Size::large, 256, 144, {});
    const thumbs::Thumbnail skipped_oversized = cache.lookup(fallback_valid, thumbs::Size::normal);
    CHECK(skipped_oversized.source == thumbs::Source::cache);
    CHECK(skipped_oversized.size == thumbs::Size::normal);
    CHECK(skipped_oversized.image.width == 128);
    CHECK(skipped_oversized.image.height == 72);

    // x-large entry (512x288) requested as normal returns downscaled to <= 128 px with consistent
    // size and preserved original/shown dimension metadata.
    const fs::path xl_clip = dir.path / "xl_clip.mp4";
    std::ofstream{xl_clip, std::ios::binary} << "video";
    write_cached(xl_clip, thumbs::Size::x_large, 512, 288,
                 {{"Thumb::Image::Width", "1920"},
                  {"Thumb::Image::Height", "1080"},
                  {"X-Nordend::Image::Width", "1280"},
                  {"X-Nordend::Image::Height", "720"}});
    const thumbs::Thumbnail downscaled = cache.lookup(xl_clip, thumbs::Size::normal);
    CHECK(downscaled.source == thumbs::Source::cache);
    CHECK(downscaled.size == thumbs::Size::normal);
    CHECK(downscaled.image.width == 128);
    CHECK(downscaled.image.height == 72);
    CHECK(downscaled.full_width == 1920);
    CHECK(downscaled.full_height == 1080);
    CHECK(downscaled.shown_width == 1280);
    CHECK(downscaled.shown_height == 720);

    // Portrait x-large entry (288x512) requested as normal keeps proportions (72x128).
    const fs::path portrait_clip = dir.path / "portrait_clip.mp4";
    std::ofstream{portrait_clip, std::ios::binary} << "video";
    write_cached(portrait_clip, thumbs::Size::x_large, 288, 512, {});
    const thumbs::Thumbnail portrait = cache.lookup(portrait_clip, thumbs::Size::normal);
    CHECK(portrait.source == thumbs::Source::cache);
    CHECK(portrait.size == thumbs::Size::normal);
    CHECK(portrait.image.width == 72);
    CHECK(portrait.image.height == 128);
}

TEST_CASE("thumbs: get() makes a smaller thumbnail from a valid larger cached one") {
    TempDir dir;
    const fs::path root = dir.path / "thumbnails";
    thumbs::Cache cache{root, "nordend-test"};
    const LoaderBack back;
    std::atomic<int> calls{0};
    nordend::picture::set_loader([&calls](const nordend::picture::LoadRequest& request) {
        calls.fetch_add(1);
        return nordend::formats::image::load(request);
    });

    const fs::path photo = dir.path / "photo.jpg";
    fs::copy_file(kData / "with-thumbnail.jpg", photo);

    const thumbs::Thumbnail xl = cache.get(photo, thumbs::Size::x_large);
    REQUIRE(xl.source == thumbs::Source::decoded);
    REQUIRE(calls.load() == 1);

    const thumbs::Thumbnail small = cache.get(photo, thumbs::Size::normal);
    CHECK(small.source == thumbs::Source::cache);
    CHECK(small.size == thumbs::Size::normal);
    CHECK(small.image.width == 85);
    CHECK(small.image.height == 128);
    CHECK(small.full_width == 320);
    CHECK(small.full_height == 480);
    CHECK(calls.load() == 1);
    CHECK(fs::exists(cache.path_for(photo, thumbs::Size::normal)));
    // Intermediate sizes are not created on the side.
    CHECK_FALSE(fs::exists(cache.path_for(photo, thumbs::Size::large)));
    CHECK_FALSE(fs::exists(cache.path_for(photo, thumbs::Size::xx_large)));

    // After the file's mtime changes, the stale larger thumbnail is ignored and the loader runs.
    fs::last_write_time(photo, fs::last_write_time(photo) + std::chrono::seconds{10});

    const thumbs::Thumbnail refreshed = cache.get(photo, thumbs::Size::large);
    CHECK(refreshed.source == thumbs::Source::decoded);
    CHECK(calls.load() == 2);
}
