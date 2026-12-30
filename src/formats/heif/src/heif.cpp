#include "nordend/formats/heif/heif.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <libheif/heif.h>
#include <libheif/heif_items.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "fd_file.hpp"
#include "nordend/formats/image/decode.hpp"
#include "nordend/formats/image/photo.hpp"
#include "nordend/picture/scale.hpp"

namespace nordend::formats::heif {
namespace {

using picture::Failure;
using picture::Loaded;

template <auto Free>
struct Deleter {
    template <typename T>
    void operator()(T* held) const {
        Free(held);
    }
};

using Context = std::unique_ptr<heif_context, Deleter<heif_context_free>>;
using Handle = std::unique_ptr<const heif_image_handle, Deleter<heif_image_handle_release>>;
using Pixels = std::unique_ptr<const heif_image, Deleter<heif_image_release>>;
using Options = std::unique_ptr<heif_decoding_options, Deleter<heif_decoding_options_free>>;

constexpr std::uint64_t kMaxPixels = image::DecodeOptions{}.max_pixels;
// libheif counts whole tiles, which reach past the edges of a photo close to the limit.
constexpr std::uint64_t kMaxTilePixels = kMaxPixels + (kMaxPixels / 8);
// Of the cage's 4 GiB: the rest is for the file, and the picture's copy on its way out.
constexpr std::uint64_t kMaxMemory = std::uint64_t{2} << 30U;
constexpr std::size_t kMaxExif = std::size_t{1} << 20U;

struct Photo {
    std::vector<std::uint8_t> bytes;  // libheif reads from here: it outlives the context
    Context context;
    Handle primary;
    Failure failure{Failure::none};
    std::string detail;

    void fail(Failure why, std::string what) {
        failure = why;
        detail = std::move(what);
    }
};

Failure failure_of(const heif_error& error) {
    if (error.subcode == heif_suberror_Security_limit_exceeded) {
        return Failure::too_large;
    }
    if (error.code == heif_error_Unsupported_filetype ||
        error.code == heif_error_Unsupported_feature ||
        error.subcode == heif_suberror_No_ftyp_box) {
        return Failure::unknown_format;
    }
    return Failure::damaged;
}

// The file and its primary image, nothing decoded yet.
Photo open(int fd) {
    Photo photo;
    const std::optional<image::detail::FdFile> file = image::detail::FdFile::of(fd);
    if (file && file->size() == 0) {
        photo.fail(Failure::damaged, "empty file");
        return photo;
    }
    if (file) {
        photo.bytes = file->read_exactly(0, file->size());
    }
    if (photo.bytes.empty()) {
        photo.fail(Failure::unreadable, "cannot read the file");
        return photo;
    }
    photo.context.reset(heif_context_alloc());
    heif_context* const context = photo.context.get();
    heif_security_limits* const limits = heif_context_get_security_limits(context);
    limits->max_image_size_pixels = kMaxTilePixels;
    limits->max_total_memory = kMaxMemory;
    heif_context_set_max_decoding_threads(context, 0);
    heif_error error = heif_context_read_from_memory_without_copy(context, photo.bytes.data(),
                                                                  photo.bytes.size(), nullptr);
    if (error.code == heif_error_Ok) {
        heif_image_handle* primary = nullptr;
        error = heif_context_get_primary_image_handle(context, &primary);
        photo.primary.reset(primary);
    }
    if (error.code != heif_error_Ok) {
        photo.fail(failure_of(error), error.message);
    }
    return photo;
}

// Whether any image of the file is HEVC; else they are taken for AV1.
bool holds_hevc(const heif_context* context) {
    std::vector<heif_item_id> items(
        static_cast<std::size_t>(std::max(0, heif_context_get_number_of_items(context))));
    heif_context_get_list_of_item_IDs(context, items.data(), static_cast<int>(items.size()));
    return std::ranges::any_of(items, [&](heif_item_id item) {
        return heif_item_get_item_type(context, item) == heif_fourcc('h', 'v', 'c', '1');
    });
}

// The primary image's pixels, turned as the file says; empty with photo's failure set.
picture::Image decode(Photo& photo) {
    const auto width = static_cast<std::uint64_t>(heif_image_handle_get_width(photo.primary.get()));
    const auto height =
        static_cast<std::uint64_t>(heif_image_handle_get_height(photo.primary.get()));
    if (width * height > kMaxPixels) {
        photo.fail(Failure::too_large, picture::kTooLarge);
        return {};
    }
    const bool hevc = holds_hevc(photo.context.get());
    if (heif_have_decoder_for_format(hevc ? heif_compression_HEVC : heif_compression_AV1) == 0) {
        photo.fail(hevc ? Failure::no_hevc_decoder : Failure::no_av1_decoder,
                   "libheif has no decoder for it");
        return {};
    }
    const Options options{heif_decoding_options_alloc()};
    options->convert_hdr_to_8bit = 1;
    // No thread may start in the cage. libheif's HEVC decoder takes 1 for one thread beside its
    // own, and 0 for 1: only a negative number starts none. The AV1 ones take 1 for their own.
    options->num_codec_threads = hevc ? -1 : 1;
    heif_image* made = nullptr;
    const heif_error error = heif_decode_image(photo.primary.get(), &made, heif_colorspace_RGB,
                                               heif_chroma_interleaved_RGBA, options.get());
    const Pixels pixels{made};
    if (error.code != heif_error_Ok) {
        photo.fail(failure_of(error), error.message);
        return {};
    }
    std::size_t stride = 0;
    const std::uint8_t* const rows =
        heif_image_get_plane_readonly2(made, heif_channel_interleaved, &stride);
    const int columns = heif_image_get_width(made, heif_channel_interleaved);
    const int lines = heif_image_get_height(made, heif_channel_interleaved);
    if (rows == nullptr || columns <= 0 || lines <= 0) {
        photo.fail(Failure::damaged, "no pixels");
        return {};
    }
    picture::Image image{.width = static_cast<std::uint32_t>(columns),
                         .height = static_cast<std::uint32_t>(lines),
                         .rgba = {}};
    const std::size_t row = std::size_t{image.width} * 4;
    image.rgba.resize(row * image.height);
    for (std::size_t y = 0; y < image.height; ++y) {
        std::copy_n(rows + (y * stride), row, image.rgba.data() + (y * row));
    }
    return image;
}

}  // namespace

void load_decoders() {
    std::vector<std::filesystem::path> directories;
    const char* const* const known = heif_get_plugin_directories();
    for (const char* const* each = known; *each != nullptr; ++each) {
        directories.emplace_back(*each);
    }
    heif_free_plugin_directories(known);
    // Nowhere to look: heif_init would load every plugin it finds.
    ::setenv("LIBHEIF_PLUGIN_PATH", ":", 1);  // NOLINT(concurrency-mt-unsafe): one thread
    heif_init(nullptr);
    const auto load_one = [&](heif_compression_format format,
                              std::initializer_list<const char*> names) {
        for (const char* const name : names) {
            for (const std::filesystem::path& directory : directories) {
                if (heif_have_decoder_for_format(format) != 0) {
                    return;
                }
                const std::filesystem::path plugin = directory / name;
                std::error_code error;
                if (std::filesystem::exists(plugin, error)) {
                    const heif_plugin_info* info = nullptr;
                    heif_load_plugin(plugin.c_str(), &info);
                }
            }
        }
    };
    load_one(heif_compression_AV1, {"libheif-dav1d.so", "libheif-aomdec.so"});
    load_one(heif_compression_HEVC, {"libheif-libde265.so"});
}

Loaded load(int fd, std::uint32_t max_width, std::uint32_t max_height) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration<float, std::milli>(to - from).count();
    };
    const Clock::time_point started = Clock::now();
    Photo photo = open(fd);
    Loaded result;
    picture::Image image;
    if (photo.failure == Failure::none) {
        image = decode(photo);
    }
    if (photo.failure != Failure::none) {
        result.failure = photo.failure;
        result.detail = std::move(photo.detail);
        return result;
    }
    const Clock::time_point decoded = Clock::now();
    result.full_width = result.shown_width = result.stages.decoded_width = image.width;
    result.full_height = result.shown_height = result.stages.decoded_height = image.height;
    result.image = picture::scale_to_fit(image, max_width, max_height);
    result.stages.decode_ms = ms(started, decoded);
    result.stages.scale_ms = ms(decoded, Clock::now());
    return result;
}

picture::PhotoInfo read_photo_info(int fd) {
    const Photo photo = open(fd);
    if (photo.failure != Failure::none) {
        return {};
    }
    const heif_image_handle* const primary = photo.primary.get();
    picture::PhotoInfo info;
    heif_item_id item = 0;
    if (heif_image_handle_get_list_of_metadata_block_IDs(primary, "Exif", &item, 1) == 1) {
        const std::size_t size = heif_image_handle_get_metadata_size(primary, item);
        std::vector<std::uint8_t> block(size <= kMaxExif ? size : 0);
        // Its first four bytes say how far after them the EXIF starts.
        if (block.size() > 4 &&
            heif_image_handle_get_metadata(primary, item, block.data()).code == heif_error_Ok) {
            const std::size_t skip = (std::size_t{block[0]} << 24U) |
                                     (std::size_t{block[1]} << 16U) |
                                     (std::size_t{block[2]} << 8U) | block[3];
            if (skip < block.size() - 4) {
                info = image::read_exif(std::span{block}.subspan(4 + skip));
            }
        }
    }
    // Upright already, the file's own rotation applied: the EXIF orientation says the same again.
    info.width = static_cast<std::uint32_t>(heif_image_handle_get_width(primary));
    info.height = static_cast<std::uint32_t>(heif_image_handle_get_height(primary));
    return info;
}

}  // namespace nordend::formats::heif
