#include "layered.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "nordend/archive/archive.hpp"
#include "nordend/formats/archive/archive.hpp"
#include "nordend/picture/png.hpp"

namespace nordend::formats::image::detail {
namespace {

constexpr std::uint32_t kMaxZipEntries = 65'536;
constexpr std::uint32_t kMaxZipPathBytes = 1024;
// Exceeds archive::copy's 64 KiB chunk so the 33-byte PNG header always reaches memfd.
constexpr std::uint64_t kHeaderReadCap = (std::uint64_t{64} * 1024) + 64;

struct Unmap {
    void* ptr;
    std::size_t size;

    Unmap(void* mapped, std::size_t bytes) : ptr{mapped}, size{bytes} {}

    ~Unmap() { ::munmap(ptr, size); }

    Unmap(const Unmap&) = delete;
    Unmap& operator=(const Unmap&) = delete;
    Unmap(Unmap&&) = delete;
    Unmap& operator=(Unmap&&) = delete;
};

Problem problem_of(nordend::archive::Failure failure) noexcept {
    using F = nordend::archive::Failure;
    if (failure == F::not_archive) {
        return Problem::unknown_format;
    }
    if (failure == F::too_large) {
        return Problem::too_large;
    }
    return failure == F::unreadable ? Problem::unreadable : Problem::damaged;
}

Decoded fail(Problem problem, std::string error) {
    Decoded out;
    out.problem = problem;
    out.error = std::move(error);
    return out;
}

const nordend::archive::Entry* find_first(std::span<const nordend::archive::Entry> entries,
                                          std::string_view name) noexcept {
    const auto it = std::ranges::find(entries, name, &nordend::archive::Entry::path);
    return it != entries.end() ? &*it : nullptr;
}

void read_png_dimensions(int fd, const nordend::archive::Entry& entry, std::uint32_t& width,
                         std::uint32_t& height) {
    if (entry.type != nordend::archive::Type::file ||
        entry.unreadable != nordend::archive::Unreadable::none ||
        entry.size > kMaxLayeredPngBytes) {
        return;
    }
    const int memfd = ::memfd_create("nordend-layered-hdr", MFD_CLOEXEC);
    if (memfd < 0) {
        return;
    }
    static_cast<void>(formats::archive::read_entry(fd, nordend::archive::Format::zip, entry, memfd,
                                                   kHeaderReadCap));
    std::array<std::uint8_t, 33> head{};
    const bool got =
        ::pread(memfd, head.data(), head.size(), 0) == static_cast<ssize_t>(head.size());
    ::close(memfd);
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    if (got && picture::png_dimensions(head, w, h) && w <= 65535 && h <= 65535 &&
        std::uint64_t{w} * h <= DecodeOptions{}.max_pixels) {
        width = w;
        height = h;
    }
}

// Unpacks one ZIP entry into a bounded memfd (never allocating from ZIP header sizes) and decodes
// it as PNG. When min_w/min_h are non-zero and the PNG is smaller than both, sets too_small and
// unmaps before returning.
Decoded decode_entry(int fd, const nordend::archive::Entry& entry, std::uint32_t min_w,
                     std::uint32_t min_h, bool& too_small) {
    if (entry.type != nordend::archive::Type::file ||
        entry.unreadable != nordend::archive::Unreadable::none) {
        return fail(Problem::damaged, entry.unreadable == nordend::archive::Unreadable::encrypted
                                          ? "encrypted entry"
                                          : "unreadable entry");
    }
    if (entry.size > kMaxLayeredPngBytes) {
        return fail(Problem::too_large, "entry exceeds size limit");
    }
    const int memfd = ::memfd_create("nordend-layered", MFD_CLOEXEC);
    if (memfd < 0) {
        return fail(Problem::unreadable, "cannot allocate memory");
    }
    const nordend::archive::Read read = formats::archive::read_entry(
        fd, nordend::archive::Format::zip, entry, memfd, kMaxLayeredPngBytes);
    if (read.failure != nordend::archive::Failure::none) {
        ::close(memfd);
        return fail(problem_of(read.failure), read.detail);
    }
    struct stat info{};
    if (read.bytes == 0 || read.bytes > kMaxLayeredPngBytes || ::fstat(memfd, &info) != 0 ||
        std::cmp_not_equal(info.st_size, read.bytes)) {
        ::close(memfd);
        return fail(read.bytes > kMaxLayeredPngBytes ? Problem::too_large : Problem::damaged,
                    read.bytes == 0 ? "empty entry" : "entry size mismatch");
    }
    const auto length = static_cast<std::size_t>(read.bytes);
    void* mapped = ::mmap(nullptr, length, PROT_READ, MAP_PRIVATE, memfd, 0);
    ::close(memfd);
    if (mapped == MAP_FAILED) {
        return fail(Problem::unreadable, "cannot map entry");
    }
    const Unmap guard{mapped, length};
    const std::span<const std::uint8_t> bytes{static_cast<const std::uint8_t*>(mapped), length};
    if (sniff(bytes) != Format::png) {
        return fail(Problem::damaged, "preview entry is not a PNG");
    }
    if (min_w > 0 && min_h > 0) {
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        if (picture::png_dimensions(bytes, w, h) && w < min_w && h < min_h) {
            too_small = true;
            return {};
        }
    }
    return decode(bytes, {.apply_orientation = false});
}

}  // namespace

bool is_layered_container(std::span<const std::uint8_t> head) noexcept {
    using namespace std::string_view_literals;
    for (const std::string_view magic : {"PK\x03\x04"sv, "PK\x05\x06"sv, "PK\x07\x08"sv}) {
        if (head.size() >= magic.size() &&
            std::equal(magic.begin(), magic.end(), head.begin(),
                       [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; })) {
            return true;
        }
    }
    return false;
}

Decoded decode_layered(int fd, std::uint32_t max_width, std::uint32_t max_height, Loaded& result) {
    const nordend::archive::Listing listing = formats::archive::list(
        fd, {.max_entries = kMaxZipEntries, .max_path_bytes = kMaxZipPathBytes});
    if (listing.failure != nordend::archive::Failure::none) {
        return fail(problem_of(listing.failure), listing.detail);
    }
    if (listing.format != nordend::archive::Format::zip) {
        return fail(Problem::unknown_format, "not a layered picture");
    }
    const std::span<const nordend::archive::Entry> entries{listing.entries};
    const nordend::archive::Entry* const full = find_first(entries, "mergedimage.png");
    const nordend::archive::Entry* small = find_first(entries, "preview.png");
    if (small == nullptr) {
        small = find_first(entries, "Thumbnails/thumbnail.png");
    }
    if (full == nullptr && small == nullptr) {
        return fail(Problem::unknown_format, "not a layered picture");
    }

    Decoded first_error;
    const auto try_entry = [&](const nordend::archive::Entry& entry, std::uint32_t min_w,
                               std::uint32_t min_h, bool& too_small) -> Decoded {
        Decoded decoded = decode_entry(fd, entry, min_w, min_h, too_small);
        if (!decoded.error.empty()) {
            if (first_error.error.empty() || decoded.problem == Problem::unreadable) {
                first_error = std::move(decoded);
            }
            return {};
        }
        return decoded;
    };

    const bool bounded = max_width > 0 && max_height > 0;
    bool retry_small = false;
    if (small != nullptr && bounded) {
        if (Decoded decoded = try_entry(*small, full != nullptr ? max_width : 0,
                                        full != nullptr ? max_height : 0, retry_small);
            !decoded.image.empty()) {
            result.from_preview = true;
            if (full == nullptr) {
                result.shown_width = decoded.image.width;
                result.shown_height = decoded.image.height;
            } else {
                read_png_dimensions(fd, *full, result.full_width, result.full_height);
                result.shown_width = result.full_width;
                result.shown_height = result.full_height;
            }
            return decoded;
        }
    }
    if (full != nullptr) {
        bool ignored = false;
        if (Decoded decoded = try_entry(*full, 0, 0, ignored); !decoded.image.empty()) {
            result.full_width = result.shown_width = decoded.image.width;
            result.full_height = result.shown_height = decoded.image.height;
            return decoded;
        }
    }
    if (small != nullptr && (!bounded || retry_small) &&
        first_error.problem != Problem::unreadable) {
        bool ignored = false;
        if (Decoded decoded = try_entry(*small, 0, 0, ignored); !decoded.image.empty()) {
            result.from_preview = true;
            result.shown_width = decoded.image.width;
            result.shown_height = decoded.image.height;
            return decoded;
        }
    }
    return !first_error.error.empty() ? first_error : fail(Problem::damaged, "no readable preview");
}

}  // namespace nordend::formats::image::detail
