#include <cstring>
#include <memory>
#include <webp/decode.h>
#include <webp/demux.h>

#include "decoders.hpp"
#include "icc.hpp"

namespace nordend::formats::image::detail {
namespace {

struct DemuxDeleter {
    void operator()(WebPDemuxer* demux) const { WebPDemuxDelete(demux); }
};

struct AnimDecoderDeleter {
    void operator()(WebPAnimDecoder* decoder) const { WebPAnimDecoderDelete(decoder); }
};

// The orientation in the file's EXIF chunk and its ICC profile, if it has them.
void read_chunks(const WebPData& data, Decoded& result) {
    const std::unique_ptr<WebPDemuxer, DemuxDeleter> demux{WebPDemux(&data)};
    const std::uint32_t has = demux ? WebPDemuxGetI(demux.get(), WEBP_FF_FORMAT_FLAGS) : 0;
    WebPChunkIterator chunk{};
    if ((has & EXIF_FLAG) != 0 && WebPDemuxGetChunk(demux.get(), "EXIF", 1, &chunk) != 0) {
        result.orientation = exif_orientation({chunk.chunk.bytes, chunk.chunk.size});
    }
    WebPDemuxReleaseChunkIterator(&chunk);
    chunk = {};
    if ((has & ICCP_FLAG) != 0 && WebPDemuxGetChunk(demux.get(), "ICCP", 1, &chunk) != 0 &&
        chunk.chunk.size <= kMaxIcc) {
        result.icc.assign(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
    }
    WebPDemuxReleaseChunkIterator(&chunk);
}

}  // namespace

void decode_webp(std::span<const std::uint8_t> data, const DecodeOptions& options,
                 Decoded& result) {
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(data.data(), data.size(), &features) != VP8_STATUS_OK ||
        features.width <= 0 || features.height <= 0) {
        result.error = "not a valid WebP file";
        return;
    }
    const auto width = static_cast<std::uint32_t>(features.width);
    const auto height = static_cast<std::uint32_t>(features.height);
    if (std::uint64_t{width} * height > options.max_pixels) {
        result.error = kTooLarge;
        return;
    }
    const WebPData webp{.bytes = data.data(), .size = data.size()};
    Image& image = result.image;
    image.width = width;
    image.height = height;
    image.rgba.resize(std::size_t{width} * height * 4);
    if (features.has_animation != 0) {
        // The first frame, composed on the canvas as the animation would show it.
        WebPAnimDecoderOptions anim_options{};
        WebPAnimDecoderOptionsInit(&anim_options);
        anim_options.color_mode = MODE_RGBA;
        anim_options.use_threads = 0;
        const std::unique_ptr<WebPAnimDecoder, AnimDecoderDeleter> decoder{
            WebPAnimDecoderNew(&webp, &anim_options)};
        std::uint8_t* frame = nullptr;
        int timestamp = 0;
        if (!decoder || WebPAnimDecoderGetNext(decoder.get(), &frame, &timestamp) == 0) {
            result.error = "cannot decode the first frame of the WebP animation";
            return;
        }
        std::memcpy(image.rgba.data(), frame, image.rgba.size());
    } else if (WebPDecodeRGBAInto(data.data(), data.size(), image.rgba.data(), image.rgba.size(),
                                  static_cast<int>(width * 4)) == nullptr) {
        result.error = "cannot decode the WebP image";
        return;
    }
    read_chunks(webp, result);
}

}  // namespace nordend::formats::image::detail
