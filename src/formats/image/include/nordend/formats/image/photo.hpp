#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

#include "nordend/picture/photo_info.hpp"

namespace nordend::formats::image {

using picture::PhotoInfo;

// Reads the metadata only (no pixels), with Nordend's own reader (camera/info.hpp). Never throws:
// a file it cannot read gives an empty PhotoInfo. Thread-safe.
[[nodiscard]] PhotoInfo read_photo_info(const std::filesystem::path& path);

// The same from a file open as fd (the caller's).
[[nodiscard]] PhotoInfo read_photo_info(int fd);

// The same from a TIFF-structured EXIF block another container keeps (HEIF). The size is left at 0:
// the container knows it.
[[nodiscard]] PhotoInfo read_exif(std::span<const std::uint8_t> exif);

}  // namespace nordend::formats::image
