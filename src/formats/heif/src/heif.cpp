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
#include <libheif/heif_properties.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "fd_file.hpp"
#include "icc.hpp"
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
using Nclx = std::unique_ptr<heif_color_profile_nclx, Deleter<heif_nclx_color_profile_free>>;
using Options = std::unique_ptr<heif_decoding_options, Deleter<heif_decoding_options_free>>;

constexpr std::uint64_t kMaxPixels = image::DecodeOptions{}.max_pixels;
// libheif counts whole tiles, which reach past the edges of a photo close to the limit.
constexpr std::uint64_t kMaxTilePixels = kMaxPixels + (kMaxPixels / 8);
// Of the cage's 4 GiB: the rest is for the file, and the picture's copy on its way out.
constexpr std::uint64_t kMaxMemory = std::uint64_t{2} << 30U;
// Read whole into memory: far more than any photo takes.
constexpr std::uint64_t kMaxFile = std::uint64_t{512} << 20U;
constexpr std::size_t kMaxExif = std::size_t{1} << 20U;
constexpr int kMaxHevcThreads = 4;

// Read before the cage closes so decoding never calls sched_getaffinity or opens /sys.
int hevc_threads = 1;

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
        error.subcode == heif_suberror_No_ftyp_box ||
        error.subcode == heif_suberror_No_matching_decoder_installed) {
        return Failure::unknown_format;
    }
    return Failure::damaged;
}

// The file and its primary image, nothing decoded yet.
Photo open(int fd) {
    Photo photo;
    const std::optional<image::detail::FdFile> file = image::detail::FdFile::of(fd);
    if (!file) {
        photo.fail(Failure::unreadable, "cannot read the file");
        return photo;
    }
    if (file->size() == 0) {
        photo.fail(Failure::damaged, "empty file");
        return photo;
    }
    // Check the ISO BMFF box header before reading the file or enforcing its size limit.
    constexpr std::size_t kHeader = 12;
    if (file->size() >= kHeader) {
        std::array<std::uint8_t, kHeader> head{};
        const std::optional<std::size_t> got = file->read_into(0, head);
        if (!got) {
            photo.fail(Failure::unreadable, "cannot read the file");
            return photo;
        }
        if (*got == kHeader &&
            (head[4] != 'f' || head[5] != 't' || head[6] != 'y' || head[7] != 'p')) {
            photo.fail(Failure::unknown_format, "not a HEIF file");
            return photo;
        }
    }
    if (file->size() > kMaxFile) {
        photo.fail(Failure::too_large, "file too large");
        return photo;
    }
    photo.bytes = file->read_exactly(0, file->size());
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

struct Coding {
    std::uint32_t codec{0};
    bool grid{false};
};

// How an image is coded ("hvc1", "av01"...) and whether it is assembled from a grid.
Coding coding_of(const heif_context* context, const heif_image_handle* image) {
    constexpr int kMostNested = 8;
    heif_item_id item = heif_image_handle_get_item_id(image);
    bool grid = false;
    for (int depth = 0; depth < kMostNested; ++depth) {
        const std::uint32_t type = heif_item_get_item_type(context, item);
        if (type == heif_fourcc('g', 'r', 'i', 'd')) {
            grid = true;
        }
        if (type != heif_fourcc('g', 'r', 'i', 'd') && type != heif_fourcc('i', 'o', 'v', 'l') &&
            type != heif_fourcc('i', 'd', 'e', 'n')) {
            return {.codec = type, .grid = grid};
        }
        std::optional<heif_item_id> part;
        for (int i = 0; !part; ++i) {
            std::uint32_t kind = 0;
            heif_item_id* parts = nullptr;
            const std::size_t count =
                heif_context_get_item_references(context, item, i, &kind, &parts);
            if (count > 0 && kind == heif_fourcc('d', 'i', 'm', 'g')) {
                part = parts[0];
            }
            heif_release_item_references(context, &parts);
            if (count == 0) {
                return {};
            }
        }
        item = *part;
    }
    return {};
}

// Colours that were multiplied by their alpha, divided by it again: picture::Image has them so.
void make_straight(picture::Image& image) {
    for (std::size_t at = 0; at < image.rgba.size(); at += 4) {
        const std::uint32_t alpha = image.rgba[at + 3];
        if (alpha == 0 || alpha == 255) {
            continue;
        }
        for (std::size_t c = at; c < at + 3; ++c) {
            image.rgba[c] = static_cast<std::uint8_t>(
                std::min(255U, ((image.rgba[c] * 255U) + (alpha / 2U)) / alpha));
        }
    }
}

// How the file turns and mirrors an image, in order: degrees of "irot", or 1 and 2 for an "imir"
// that flips it vertically and horizontally.
std::vector<int> turns_of(const heif_context* context, heif_item_id item) {
    constexpr int kMostTurns = 8;
    std::array<heif_property_id, kMostTurns> ids{};
    const int count =
        heif_item_get_transformation_properties(context, item, ids.data(), kMostTurns);
    std::vector<int> turns;
    for (const heif_property_id id : std::span{ids}.first(static_cast<std::size_t>(count))) {
        const heif_item_property_type type = heif_item_get_property_type(context, item, id);
        if (type == heif_item_property_type_transform_mirror) {
            turns.push_back(1 + heif_item_get_property_transform_mirror(context, item, id));
        } else if (type == heif_item_property_type_transform_rotation) {
            const int degrees = heif_item_get_property_transform_rotation_ccw(context, item, id);
            if (degrees != 0) {
                turns.push_back(degrees);
            }
        }
    }
    return turns;
}

// The preview stored with the photo, if it is large enough for a box of max_width x max_height (the
// rule of a camera JPEG's): the smallest that is; empty when none is. One of another shape,
// turned another way, or without the photo's transparency would not look like the photo.
Handle preview_for(const Photo& photo, std::uint32_t max_width, std::uint32_t max_height) {
    constexpr int kMostPreviews = 16;
    const heif_image_handle* const primary = photo.primary.get();
    const std::int64_t width = heif_image_handle_get_width(primary);
    const std::int64_t height = heif_image_handle_get_height(primary);
    const heif_context* const context = photo.context.get();
    const std::vector<int> turns = turns_of(context, heif_image_handle_get_item_id(primary));
    std::array<heif_item_id, kMostPreviews> ids{};
    const int count =
        heif_image_handle_get_list_of_thumbnail_IDs(primary, ids.data(), kMostPreviews);
    Handle best;
    std::int64_t best_side = 0;
    for (const heif_item_id id : std::span{ids}.first(static_cast<std::size_t>(count))) {
        heif_image_handle* found = nullptr;
        if (heif_image_handle_get_thumbnail(primary, id, &found).code != heif_error_Ok) {
            continue;
        }
        Handle preview{found};
        const std::int64_t across = heif_image_handle_get_width(found);
        const std::int64_t down = heif_image_handle_get_height(found);
        const std::int64_t side = std::max(across, down);
        // Its sides are rounded, to even numbers by some.
        const bool same_shape =
            std::abs((across * height) - (down * width)) <= 2 * std::max(width, height);
        if (side >= std::max(max_width, max_height) && (!best || side < best_side) && same_shape &&
            heif_image_handle_has_alpha_channel(found) ==
                heif_image_handle_has_alpha_channel(primary) &&
            heif_image_handle_is_premultiplied_alpha(found) ==
                heif_image_handle_is_premultiplied_alpha(primary) &&
            turns_of(context, id) == turns) {
            best = std::move(preview);
            best_side = side;
        }
    }
    return best;
}

// The image's pixels, turned as the file says; empty with photo's failure set.
picture::Image decode(Photo& photo, const heif_image_handle* handle, bool parallel) {
    const auto width = static_cast<std::uint64_t>(heif_image_handle_get_width(handle));
    const auto height = static_cast<std::uint64_t>(heif_image_handle_get_height(handle));
    if (width * height > kMaxPixels) {
        photo.fail(Failure::too_large, picture::kTooLarge);
        return {};
    }
    const Coding coding = coding_of(photo.context.get(), handle);
    const bool hevc = coding.codec == heif_fourcc('h', 'v', 'c', '1');
    const bool av1 = coding.codec == heif_fourcc('a', 'v', '0', '1');
    if ((hevc && heif_have_decoder_for_format(heif_compression_HEVC) == 0) ||
        (av1 && heif_have_decoder_for_format(heif_compression_AV1) == 0)) {
        photo.fail(hevc ? Failure::no_hevc_decoder : Failure::no_av1_decoder,
                   "libheif has no decoder for it");
        return {};
    }
    const Options options{heif_decoding_options_alloc()};
    options->convert_hdr_to_8bit = 1;
    const int threads = parallel ? hevc_threads : 1;
    if (hevc && coding.grid) {
        // Parallelize across grid tiles; keep each tile's HEVC codec single-threaded.
        heif_context_set_max_decoding_threads(photo.context.get(), threads > 1 ? threads : 0);
        options->num_codec_threads = -1;
    } else if (hevc) {
        // Single-piece HEVC: no tile threads, let libde265 use worker threads when > 1 core.
        options->num_codec_threads = threads > 1 ? threads : -1;
    } else {
        options->num_codec_threads = 1;
    }
    heif_image* made = nullptr;
    const heif_error error = heif_decode_image(handle, &made, heif_colorspace_RGB,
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
    if (heif_image_handle_is_premultiplied_alpha(handle) != 0) {
        make_straight(image);
    }
    return image;
}

// Whether the image's nclx says PQ or HLG. It can stand next to an ICC profile, which then does not
// tell that the photo is HDR.
bool is_hdr(const heif_image_handle* image) {
    heif_color_profile_nclx* found = nullptr;
    if (heif_image_handle_get_nclx_color_profile(image, &found).code != heif_error_Ok) {
        return false;
    }
    const Nclx nclx{found};
    return nclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_PQ ||
           nclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_HLG;
}

// The ICC profile for the pixels of shown, the photo or its preview: its own, else the photo's.
// Empty when there is none, and for HDR, whose brightness would need mapping too.
std::vector<std::uint8_t> icc_for(const heif_image_handle* shown, const heif_image_handle* photo) {
    const heif_image_handle* const from =
        heif_image_handle_get_raw_color_profile_size(shown) > 0 ? shown : photo;
    const std::size_t size = heif_image_handle_get_raw_color_profile_size(from);
    if (size == 0 || size > image::detail::kMaxIcc || is_hdr(shown) || is_hdr(from)) {
        return {};
    }
    std::vector<std::uint8_t> profile(size);
    if (heif_image_handle_get_raw_color_profile(from, profile.data()).code != heif_error_Ok) {
        return {};
    }
    return profile;
}

}  // namespace

void load_decoders() {
    hevc_threads = static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1U,
                                               static_cast<unsigned>(kMaxHevcThreads)));
    std::vector<std::filesystem::path> directories;
    const char* const* const known = heif_get_plugin_directories();
    for (const char* const* each = known; *each != nullptr; ++each) {
        // The working directory, which may be anyone's, is no place for plugins.
        if (std::filesystem::path directory{*each}; directory.is_absolute()) {
            directories.push_back(std::move(directory));
        }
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
    // Before 1.22 the dav1d plugin starts threads whatever num_codec_threads says.
    if (heif_get_version_number() >= LIBHEIF_MAKE_VERSION(1U, 22U, 0U)) {
        load_one(heif_compression_AV1, {"libheif-dav1d.so"});
    }
    load_one(heif_compression_AV1, {"libheif-aomdec.so"});
    load_one(heif_compression_HEVC, {"libheif-libde265.so"});
}

Loaded load(int fd, std::uint32_t max_width, std::uint32_t max_height, bool parallel) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration<float, std::milli>(to - from).count();
    };
    const Clock::time_point started = Clock::now();
    Photo photo = open(fd);
    Loaded result;
    picture::Image image;
    std::vector<std::uint8_t> icc;
    if (photo.failure == Failure::none) {
        if (const Handle preview = preview_for(photo, max_width, max_height)) {
            image = decode(photo, preview.get(), parallel);
            result.from_preview = !image.empty();
            icc = icc_for(preview.get(), photo.primary.get());
            photo.fail(Failure::none, {});
        }
        if (image.empty()) {
            image = decode(photo, photo.primary.get(), parallel);
            icc = icc_for(photo.primary.get(), photo.primary.get());
        }
    }
    if (photo.failure != Failure::none) {
        result.failure = photo.failure;
        result.detail = std::move(photo.detail);
        return result;
    }
    const Clock::time_point decoded = Clock::now();
    result.full_width = result.shown_width =
        static_cast<std::uint32_t>(heif_image_handle_get_width(photo.primary.get()));
    result.full_height = result.shown_height =
        static_cast<std::uint32_t>(heif_image_handle_get_height(photo.primary.get()));
    result.stages.decoded_width = image.width;
    result.stages.decoded_height = image.height;
    result.image = picture::scale_to_fit(image, max_width, max_height);
    result.stages.decode_ms = ms(started, decoded);
    image::detail::to_srgb(result.image, icc);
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
