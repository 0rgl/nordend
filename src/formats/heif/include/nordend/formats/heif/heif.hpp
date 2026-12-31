#pragma once

#include <cstdint>

#include "nordend/picture/load.hpp"
#include "nordend/picture/photo_info.hpp"

// HEIC and AVIF photos, read with libheif: the file's primary image, or the preview stored with it.
// Runs in the isolated helper only (nordend-heif).
namespace nordend::formats::heif {

// Loads one AV1 and one HEVC decoder, those libheif does not carry itself: by name, never every
// plugin installed (encoders, FFmpeg...). Once, before anything else here and before the cage
// closes; with one thread running, as it changes the environment.
void load_decoders();

// The picture of the file open as fd (the caller's), upright, within max_width x max_height.
// From the preview stored with the photo when it is large enough.
// HEVC photos use up to four worker threads only when parallel is true; AVIF stays single-threaded.
[[nodiscard]] picture::Loaded load(int fd, std::uint32_t max_width, std::uint32_t max_height,
                                   bool parallel = false);

// What the file says about itself: its size, and its EXIF through Nordend's own reader.
[[nodiscard]] picture::PhotoInfo read_photo_info(int fd);

}  // namespace nordend::formats::heif
