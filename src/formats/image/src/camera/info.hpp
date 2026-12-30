#pragma once

// What a photo says about itself, read by Nordend's own code (ROADMAP 2e-3, in place of exiv2):
// the EXIF of camera files and JPEGs, each value written as exiv2 printed it ("1/2000 s",
// "F5.6", "25.0 mm", "+7/10 EV", "Aperture priority"...), and the size of images that keep it in
// a header of their own (PNG, GIF, WebP). The sidecar's rating is not read here.

#include <cstdint>
#include <span>

#include "../fd_file.hpp"
#include "nordend/picture/photo_info.hpp"

namespace nordend::formats::image::camera {

// file's information; an empty one for a file that says nothing Nordend reads. Thread-safe.
[[nodiscard]] picture::PhotoInfo read_info(const detail::FdFile& file);

// What a TIFF-structured EXIF block says, all but the size.
[[nodiscard]] picture::PhotoInfo read_exif(std::span<const std::uint8_t> exif);

}  // namespace nordend::formats::image::camera
