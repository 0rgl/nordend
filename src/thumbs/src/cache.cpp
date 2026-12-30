#include "nordend/thumbs/cache.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/picture/load.hpp"
#include "nordend/picture/png.hpp"
#include "nordend/picture/scale.hpp"
#include "nordend/picture/wuffs.hpp"
#include "nordend/thumbs/md5.hpp"

namespace nordend::thumbs {
namespace {

constexpr std::string_view kUriKey = "Thumb::URI";
constexpr std::string_view kMtimeKey = "Thumb::MTime";
constexpr std::string_view kSoftwareKey = "Software";
constexpr std::string_view kSoftwareValue = "Nordend";
constexpr std::string_view kWidthKey = "Thumb::Image::Width";
constexpr std::string_view kHeightKey = "Thumb::Image::Height";
constexpr std::string_view kShownWidthKey = "X-Nordend::Image::Width";
constexpr std::string_view kShownHeightKey = "X-Nordend::Image::Height";
// Stamped on every successful Nordend thumbnail so pre-0.16.6 Nordend thumbnails without
// dimension keys are regenerated once at large+ sizes; normal, 0.16.6, and foreign thumbnails are
// left untouched.
constexpr std::string_view kVersionKey = "X-Nordend::Thumb::Version";
constexpr std::string_view kVersionValue = "2";
constexpr std::uint32_t kMaxOriginalSide = std::uint32_t{65535} * 4;
// A cached thumbnail is at most 1024x1024 RGBA; bound reads against oversized foreign files.
constexpr std::uint64_t kMaxCachedPngBytes = std::uint64_t{32} * 1024 * 1024;
// Why a fail marker was written (the spec's X- extension keys). A marker without it, from an
// older Nordend, may stand for a failure that passes: the file is tried once more.
constexpr std::string_view kFailureKey = "X-Nordend::Failure";

std::uint32_t parse_dimension(std::string_view value) noexcept {
    std::uint32_t parsed = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || parsed == 0 ||
        parsed > kMaxOriginalSide) {
        return 0;
    }
    return parsed;
}

// The failures that last as long as the file does, by the name their marker keeps. The others
// pass (a helper that took too long, a decoder not installed yet): nothing is written for them,
// and the file is tried again the next time it is shown.
std::optional<std::string_view> lasting(picture::Failure failure) {
    switch (failure) {
        case picture::Failure::unknown_format:
            return "unknown_format";
        case picture::Failure::no_readable_preview:
            return "no_readable_preview";
        case picture::Failure::too_large:
            return "too_large";
        case picture::Failure::damaged:
            return "damaged";
        case picture::Failure::none:
        case picture::Failure::unreadable:
        case picture::Failure::unavailable:
        case picture::Failure::no_hevc_decoder:
        case picture::Failure::no_av1_decoder:
            break;
    }
    return std::nullopt;
}

// Reads exactly data.size() bytes.
bool read_exactly(int fd, std::span<std::uint8_t> data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::read(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }
    struct stat info{};
    std::vector<std::uint8_t> data;
    if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        std::cmp_less_equal(info.st_size, kMaxCachedPngBytes)) {
        data.resize(static_cast<std::size_t>(info.st_size));
        if (!read_exactly(fd, data)) {
            data.clear();
        }
    }
    ::close(fd);
    return data;
}

// Rejects cached PNGs larger than their size directory before decoding pixels.
bool png_fits(std::span<const std::uint8_t> png, std::uint32_t max_side) noexcept {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    return picture::png_dimensions(png, width, height) && width <= max_side && height <= max_side;
}

std::span<const Size> larger_sizes(Size size) noexcept {
    static constexpr std::array kLarger{Size::large, Size::x_large, Size::xx_large};
    switch (size) {
        case Size::normal:
            return kLarger;
        case Size::large:
            return std::span{kLarger}.subspan(1);
        case Size::x_large:
            return std::span{kLarger}.subspan(2);
        case Size::xx_large:
            break;
    }
    return {};
}

bool is_inside(const std::filesystem::path& file, const std::filesystem::path& root) {
    const std::filesystem::path relative = file.lexically_relative(root);
    return !relative.empty() && *relative.begin() != "..";
}

// Requested size first, then larger (closest upward), then smaller (largest downward).
std::array<Size, 4> lookup_order(Size size) noexcept {
    switch (size) {
        case Size::normal:
            return {Size::normal, Size::large, Size::x_large, Size::xx_large};
        case Size::large:
            return {Size::large, Size::x_large, Size::xx_large, Size::normal};
        case Size::x_large:
            return {Size::x_large, Size::xx_large, Size::large, Size::normal};
        case Size::xx_large:
            break;
    }
    return {Size::xx_large, Size::x_large, Size::large, Size::normal};
}

struct Match {
    bool ok{false};
    bool stale{false};
    std::uint32_t full_width{0};
    std::uint32_t full_height{0};
    std::uint32_t shown_width{0};
    std::uint32_t shown_height{0};
};

// The PNG at path was written for this URI and modification time (spec: both must match); with
// needed set, it also has that key. Reads Thumb::Image and X-Nordend::Image dimensions in the
// same pass.
Match matches(std::span<const std::uint8_t> png, const std::string& uri, std::int64_t mtime,
              std::string_view needed = {}) {
    bool uri_ok = false;
    bool mtime_ok = false;
    bool needed_ok = needed.empty();
    bool ours = false;
    bool current_version = false;
    std::uint32_t full_width = 0;
    std::uint32_t full_height = 0;
    std::uint32_t shown_width = 0;
    std::uint32_t shown_height = 0;
    for (const auto& [key, value] : picture::png_text(png)) {
        if (key == needed) {
            needed_ok = true;
        }
        if (key == kUriKey) {
            uri_ok = value == uri;
        } else if (key == kMtimeKey) {
            std::int64_t stored = 0;
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), stored);
            mtime_ok =
                error == std::errc{} && end == value.data() + value.size() && stored == mtime;
        } else if (key == kSoftwareKey) {
            ours = value == kSoftwareValue;
        } else if (key == kVersionKey) {
            current_version = value == kVersionValue;
        } else if (key == kWidthKey) {
            full_width = parse_dimension(value);
        } else if (key == kHeightKey) {
            full_height = parse_dimension(value);
        } else if (key == kShownWidthKey) {
            shown_width = parse_dimension(value);
        } else if (key == kShownHeightKey) {
            shown_height = parse_dimension(value);
        }
    }
    if (full_width == 0 || full_height == 0) {
        full_width = 0;
        full_height = 0;
    }
    if (shown_width == 0 || shown_height == 0) {
        shown_width = 0;
        shown_height = 0;
    }
    const bool has_dimensions = full_width > 0 || shown_width > 0;
    const bool stale = needed.empty() && ours && !current_version && !has_dimensions;
    return {.ok = uri_ok && mtime_ok && needed_ok,
            .stale = stale,
            .full_width = full_width,
            .full_height = full_height,
            .shown_width = shown_width,
            .shown_height = shown_height};
}

// Creates the directories down to path, the new ones private (0700, as the spec asks).
bool make_private_directories(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::path partial;
    for (const std::filesystem::path& part : path) {
        partial /= part;
        if (!std::filesystem::is_directory(partial, error) && ::mkdir(partial.c_str(), 0700) != 0 &&
            errno != EEXIST) {
            return false;
        }
    }
    return std::filesystem::is_directory(path, error);
}

// Writes the PNG of image with the spec's text to target: to a private temporary file next to
// it, then renamed, so that readers never see half a thumbnail and two writers do not mix.
bool store(const std::filesystem::path& target, const picture::Image& image, const std::string& uri,
           std::int64_t mtime, std::uint32_t full_width = 0, std::uint32_t full_height = 0,
           std::uint32_t shown_width = 0, std::uint32_t shown_height = 0,
           std::string_view failure = {}) {
    picture::PngText text{{std::string{kUriKey}, uri},
                          {std::string{kMtimeKey}, std::to_string(mtime)},
                          {std::string{kSoftwareKey}, std::string{kSoftwareValue}}};
    if (failure.empty()) {
        text.emplace_back(std::string{kVersionKey}, std::string{kVersionValue});
        if (full_width > 0 && full_height > 0) {
            text.emplace_back(std::string{kWidthKey}, std::to_string(full_width));
            text.emplace_back(std::string{kHeightKey}, std::to_string(full_height));
        }
        if (shown_width > 0 && shown_height > 0 &&
            (shown_width != full_width || shown_height != full_height)) {
            text.emplace_back(std::string{kShownWidthKey}, std::to_string(shown_width));
            text.emplace_back(std::string{kShownHeightKey}, std::to_string(shown_height));
        }
    }
    if (!failure.empty()) {
        text.emplace_back(std::string{kFailureKey}, std::string{failure});
    }
    const std::vector<std::uint8_t> png = picture::encode_png(image, text);
    if (png.empty() || !make_private_directories(target.parent_path())) {
        return false;
    }
    std::string temporary = target.string() + ".nordend-XXXXXX";
    const int fd = ::mkstemp(temporary.data());  // mode 0600
    if (fd < 0) {
        return false;
    }
    std::size_t written = 0;
    while (written < png.size()) {
        const ssize_t n = ::write(fd, png.data() + written, png.size() - written);
        if (n <= 0) {
            break;
        }
        written += static_cast<std::size_t>(n);
    }
    const bool ok = ::close(fd) == 0 && written == png.size() &&
                    ::rename(temporary.c_str(), target.c_str()) == 0;
    if (!ok) {
        ::unlink(temporary.c_str());
    }
    return ok;
}

// The Thumb::URI of the PNG at path: its chunks up to the image data are read, the rest is not.
// Empty when it has none.
std::string stored_uri(const std::filesystem::path& path) {
    constexpr std::size_t longest = std::size_t{256} * 1024;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }
    std::vector<std::uint8_t> head(8);  // the signature, then each chunk's length and type
    struct stat info{};
    if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && read_exactly(fd, head)) {
        for (std::size_t at = head.size(); head.size() < longest; at = head.size()) {
            head.resize(at + 8);
            if (!read_exactly(fd, std::span{head}.subspan(at))) {
                head.resize(at);
                break;
            }
            std::uint32_t length = 0;
            for (std::size_t i = at; i < at + 4; ++i) {
                length = (length << 8U) | head[i];
            }
            const std::string_view type{reinterpret_cast<const char*>(&head[at + 4]),  // NOLINT
                                        4};
            if (type == "IDAT" || type == "IEND" || head.size() + length + 4 > longest) {
                break;
            }
            head.resize(head.size() + length + 4);  // the data and the CRC
            if (!read_exactly(fd, std::span{head}.subspan(at + 8))) {
                head.resize(at);
                break;
            }
        }
    }
    ::close(fd);
    for (auto& [key, value] : picture::png_text(head)) {
        if (key == kUriKey) {
            return std::move(value);
        }
    }
    return {};
}

Thumbnail failure(std::string error) {
    Thumbnail thumbnail;
    thumbnail.error = std::move(error);
    return thumbnail;
}

// Reuses the closest valid larger cached thumbnail so get() avoids re-decoding the source.
std::optional<Thumbnail> scale_from_larger(const std::filesystem::path& root,
                                           const std::filesystem::path& file, Size size,
                                           const std::string& uri, std::int64_t mtime) {
    if (is_inside(file, root)) {
        return std::nullopt;
    }
    const std::uint32_t target_side = pixels(size);
    const std::string name = md5_hex(uri) + ".png";
    for (const Size candidate : larger_sizes(size)) {
        const std::vector<std::uint8_t> cached = read_file(root / directory_name(candidate) / name);
        if (cached.empty() || !png_fits(cached, pixels(candidate))) {
            continue;
        }
        const Match match = matches(cached, uri, mtime);
        if (!match.ok || match.stale || match.full_width == 0 || match.full_height == 0) {
            continue;
        }
        std::string error;
        const std::optional<picture::Image> stored = picture::decode_png(cached, error);
        if (!stored || stored->empty()) {
            continue;
        }
        const std::uint32_t expected_long =
            std::min(target_side, std::max(match.full_width, match.full_height));
        if (std::max(stored->width, stored->height) < expected_long) {
            continue;
        }
        picture::Image image = picture::scale_to_fit(*stored, target_side, target_side);
        static_cast<void>(store(root / directory_name(size) / name, image, uri, mtime,
                                match.full_width, match.full_height, match.shown_width,
                                match.shown_height));
        return Thumbnail{.image = std::move(image),
                         .size = size,
                         .full_width = match.full_width,
                         .full_height = match.full_height,
                         .shown_width = match.shown_width,
                         .shown_height = match.shown_height,
                         .source = Source::cache,
                         .error = {}};
    }
    return std::nullopt;
}

}  // namespace

std::uint32_t pixels(Size size) noexcept {
    switch (size) {
        case Size::normal:
            return 128;
        case Size::large:
            return 256;
        case Size::x_large:
            return 512;
        case Size::xx_large:
            break;
    }
    return 1024;
}

std::string_view directory_name(Size size) noexcept {
    switch (size) {
        case Size::normal:
            return "normal";
        case Size::large:
            return "large";
        case Size::x_large:
            return "x-large";
        case Size::xx_large:
            break;
    }
    return "xx-large";
}

Size size_for(std::uint32_t side) noexcept {
    for (const Size size : {Size::normal, Size::large, Size::x_large}) {
        if (side <= pixels(size)) {
            return size;
        }
    }
    return Size::xx_large;
}

std::string_view source_name(Source source) noexcept {
    switch (source) {
        case Source::cache:
            return "cache";
        case Source::preview:
            return "preview";
        case Source::decoded:
            return "decoded";
        case Source::failed:
            break;
    }
    return "failed";
}

std::filesystem::path default_root() {
    // NOLINTBEGIN(concurrency-mt-unsafe): read at startup, before any thread looks at it
    const char* cache = std::getenv("XDG_CACHE_HOME");
    if (cache != nullptr && *cache == '/') {
        return std::filesystem::path{cache} / "thumbnails";
    }
    const char* home = std::getenv("HOME");
    // NOLINTEND(concurrency-mt-unsafe)
    return std::filesystem::path{home != nullptr ? home : "/"} / ".cache" / "thumbnails";
}

Cache::Cache(std::filesystem::path root, std::string app)
    : root_{std::move(root)}, app_{std::move(app)} {}

std::filesystem::path Cache::path_for(const std::filesystem::path& file, Size size) const {
    return root_ / directory_name(size) / (md5_hex(file_uri(file)) + ".png");
}

std::filesystem::path Cache::fail_path(const std::filesystem::path& file) const {
    return root_ / "fail" / app_ / (md5_hex(file_uri(file)) + ".png");
}

std::vector<std::filesystem::path> Cache::forgettable_folders() const {
    std::vector<std::filesystem::path> folders;
    for (const Size size : {Size::normal, Size::large, Size::x_large, Size::xx_large}) {
        folders.push_back(root_ / directory_name(size));
    }
    // Every Nordend's markers ("nordend-0.10.1", "nordend-dev"), not other apps'.
    std::error_code error;
    for (std::filesystem::directory_iterator it{root_ / "fail", error}, end; !error && it != end;
         it.increment(error)) {
        if (it->path().filename().string().starts_with("nordend")) {
            folders.push_back(it->path());
        }
    }
    return folders;
}

void Cache::forget(std::span<const std::filesystem::path> files) const {
    if (files.empty()) {
        return;
    }
    const std::vector<std::filesystem::path> folders = forgettable_folders();
    for (const std::filesystem::path& file : files) {
        const std::string name = md5_hex(file_uri(file)) + ".png";
        for (const std::filesystem::path& folder : folders) {
            ::unlink((folder / name).c_str());
        }
    }
}

void Cache::forget_inside(std::span<const std::filesystem::path> folders,
                          const core::CancelToken& token) const {
    std::vector<std::string> prefixes;
    for (const std::filesystem::path& folder : folders) {
        prefixes.push_back(file_uri(folder) + "/");
    }
    if (prefixes.empty()) {
        return;
    }
    for (const std::filesystem::path& folder : forgettable_folders()) {
        std::error_code error;
        for (std::filesystem::directory_iterator it{folder, error}, end; !error && it != end;
             it.increment(error)) {
            if (token.cancelled()) {
                return;
            }
            if (it->path().extension() != ".png") {
                continue;
            }
            const std::string uri = stored_uri(it->path());
            if (std::ranges::any_of(
                    prefixes, [&](const std::string& prefix) { return uri.starts_with(prefix); })) {
                ::unlink(it->path().c_str());
            }
        }
    }
}

Thumbnail Cache::get(const std::filesystem::path& file, Size size,
                     const std::function<bool()>& stopped, std::string_view mime) const {
    struct stat info{};
    if (::stat(file.c_str(), &info) != 0) {
        return failure(std::error_code{errno, std::generic_category()}.message());
    }
    // The spec (6.1): a file that cannot be read gets nothing from the cache, nor anything
    // written to it, so that its thumbnail comes once its permissions allow it.
    if (::access(file.c_str(), R_OK) != 0) {
        return failure(std::error_code{errno, std::generic_category()}.message());
    }
    if (skipped(file)) {
        return make(file, size, false, info.st_mtime, stopped, mime);
    }
    const std::string uri = file_uri(file);
    const std::uint32_t max_side = pixels(size);
    const std::vector<std::uint8_t> cached = read_file(path_for(file, size));
    if (const Match match = cached.empty() || !png_fits(cached, max_side)
                                ? Match{}
                                : matches(cached, uri, info.st_mtime);
        match.ok && (!match.stale || size == Size::normal)) {
        // Our own PNGs (or another app's, the same spec): read here, with wuffs, PNG only.
        std::string error;
        if (std::optional<picture::Image> stored = picture::decode_png(cached, error);
            stored && !stored->empty() && stored->width <= max_side && stored->height <= max_side) {
            return {.image = std::move(*stored),
                    .size = size,
                    .full_width = match.full_width,
                    .full_height = match.full_height,
                    .shown_width = match.shown_width,
                    .shown_height = match.shown_height,
                    .source = Source::cache,
                    .error = {}};
        }
    }
    if (std::optional<Thumbnail> scaled =
            scale_from_larger(root_, file, size, uri, info.st_mtime)) {
        return std::move(*scaled);
    }
    const std::vector<std::uint8_t> failed = read_file(fail_path(file));
    if (!failed.empty() && matches(failed, uri, info.st_mtime, kFailureKey).ok) {
        return failure("failed before, and unchanged since");
    }
    return make(file, size, true, info.st_mtime, stopped, mime);
}

Thumbnail Cache::lookup(const std::filesystem::path& file, Size size) const {
    struct stat info{};
    if (::stat(file.c_str(), &info) != 0) {
        return failure(std::error_code{errno, std::generic_category()}.message());
    }
    // The spec (6.1): a file that cannot be read gets nothing from the cache.
    if (::access(file.c_str(), R_OK) != 0) {
        return failure(std::error_code{errno, std::generic_category()}.message());
    }
    if (skipped(file)) {
        return failure("in a skipped folder");
    }
    return lookup_for_mtime(file, info.st_mtime, size);
}

Thumbnail Cache::lookup_cached(const std::filesystem::path& file, std::int64_t mtime,
                               Size size) const {
    if (skipped_lexically(file)) {
        return failure("in a skipped folder");
    }
    return lookup_for_mtime(file, mtime, size);
}

Thumbnail Cache::lookup_for_mtime(const std::filesystem::path& file, std::int64_t mtime,
                                  Size size) const {
    if (is_inside(file, root_)) {
        return failure("a thumbnail itself");
    }
    const std::string uri = file_uri(file);
    const std::string name = md5_hex(uri) + ".png";
    const std::uint32_t target_side = pixels(size);
    for (const Size candidate : lookup_order(size)) {
        const std::vector<std::uint8_t> cached =
            read_file(root_ / directory_name(candidate) / name);
        const std::uint32_t max_side = pixels(candidate);
        if (cached.empty() || !png_fits(cached, max_side)) {
            continue;
        }
        const Match match = matches(cached, uri, mtime);
        // Require matching URI and MTime and reject stale entries even at normal size.
        if (!match.ok || match.stale) {
            continue;
        }
        std::string error;
        if (std::optional<picture::Image> stored = picture::decode_png(cached, error);
            stored && !stored->empty() && stored->width <= max_side && stored->height <= max_side) {
            const bool from_larger = max_side > target_side;
            const bool needs_scale =
                from_larger && (stored->width > target_side || stored->height > target_side);
            picture::Image image = needs_scale
                                       ? picture::scale_to_fit(*stored, target_side, target_side)
                                       : std::move(*stored);
            return {.image = std::move(image),
                    .size = from_larger ? size : candidate,
                    .full_width = match.full_width,
                    .full_height = match.full_height,
                    .shown_width = match.shown_width,
                    .shown_height = match.shown_height,
                    .source = Source::cache,
                    .error = {}};
        }
    }
    return failure("not in cache");
}

Thumbnail Cache::make(const std::filesystem::path& file, Size size) const {
    struct stat info{};
    if (::stat(file.c_str(), &info) != 0) {
        return failure(std::error_code{errno, std::generic_category()}.message());
    }
    return make(file, size, !skipped(file), info.st_mtime);
}

namespace {

// path without "." or "..", nor a slash at the end.
std::string normal(const std::filesystem::path& path) {
    std::string text = path.lexically_normal().string();
    while (text.size() > 1 && text.ends_with('/')) {
        text.pop_back();
    }
    return text;
}

bool inside_any(const std::string& path, const std::vector<std::string>& folders) {
    return std::ranges::any_of(folders, [&](const std::string& folder) {
        return folder == "/" || (path.starts_with(folder) && path.size() > folder.size() &&
                                 path[folder.size()] == '/');
    });
}

}  // namespace

void Cache::set_skipped(std::span<const std::filesystem::path> folders) {
    auto skipped = std::make_shared<Skipped>();
    for (const std::filesystem::path& folder : folders) {
        skipped->folders.push_back(normal(folder));
    }
    const std::scoped_lock lock{skipped_mutex_};
    skipped_ = std::move(skipped);
}

bool Cache::skipped_lexically(const std::filesystem::path& file) const {
    std::shared_ptr<Skipped> skipped;
    {
        const std::scoped_lock lock{skipped_mutex_};
        skipped = skipped_;
    }
    return skipped && !skipped->folders.empty() && inside_any(normal(file), skipped->folders);
}

bool Cache::skipped(const std::filesystem::path& file) const {
    std::shared_ptr<Skipped> skipped;
    {
        const std::scoped_lock lock{skipped_mutex_};
        skipped = skipped_;
    }
    if (!skipped || skipped->folders.empty()) {
        return false;
    }
    if (inside_any(normal(file), skipped->folders)) {
        return true;
    }
    // Through links: the folders resolved once, on the first worker that asks.
    std::call_once(skipped->resolving, [&] {
        for (const std::string& folder : skipped->folders) {
            std::error_code error;
            const std::filesystem::path real = std::filesystem::weakly_canonical(folder, error);
            skipped->real.push_back(error ? folder : normal(real));
        }
    });
    std::error_code error;
    const std::filesystem::path real = std::filesystem::weakly_canonical(file, error);
    return !error && inside_any(normal(real), skipped->real);
}

Thumbnail Cache::make(const std::filesystem::path& file, Size size, bool kept, std::int64_t mtime,
                      const std::function<bool()>& stopped, std::string_view mime) const {
    const std::string uri = file_uri(file);
    if (is_inside(file, root_)) {
        return failure("a thumbnail itself");  // the spec: never thumbnail the cache
    }
    const std::uint32_t side = pixels(size);
    picture::Loaded loaded = picture::load_picture({.path = file,
                                                    .max_width = side,
                                                    .max_height = side,
                                                    .stopped = stopped,
                                                    .mime = std::string{mime}});
    if (loaded.failure != picture::Failure::none) {
        if (stopped && stopped()) {
            return failure("stopped");  // no longer wanted, and not a failure of the file's
        }
        // A lasting failure is remembered, so that it is not tried again until the file changes.
        if (const std::optional<std::string_view> why = lasting(loaded.failure); why && kept) {
            const picture::Image blank{.width = 1, .height = 1, .rgba = {0, 0, 0, 0}};
            static_cast<void>(store(fail_path(file), blank, uri, mtime, 0, 0, 0, 0, *why));
        }
        return failure(std::string{loaded.error()} + " (" + loaded.detail + ")");
    }
    const bool has_full = loaded.full_width >= 1 && loaded.full_width <= kMaxOriginalSide &&
                          loaded.full_height >= 1 && loaded.full_height <= kMaxOriginalSide;
    const std::uint32_t full_width = has_full ? loaded.full_width : 0;
    const std::uint32_t full_height = has_full ? loaded.full_height : 0;
    const bool has_shown = loaded.shown_width >= 1 && loaded.shown_width <= kMaxOriginalSide &&
                           loaded.shown_height >= 1 && loaded.shown_height <= kMaxOriginalSide &&
                           (loaded.shown_width != full_width || loaded.shown_height != full_height);
    const std::uint32_t shown_width = has_shown ? loaded.shown_width : 0;
    const std::uint32_t shown_height = has_shown ? loaded.shown_height : 0;
    if (kept) {
        static_cast<void>(store(path_for(file, size), loaded.image, uri, mtime, full_width,
                                full_height, shown_width, shown_height));
    }
    return {.image = std::move(loaded.image),
            .size = size,
            .full_width = full_width,
            .full_height = full_height,
            .shown_width = shown_width,
            .shown_height = shown_height,
            .source = loaded.from_preview ? Source::preview : Source::decoded,
            .error = {}};
}

}  // namespace nordend::thumbs
