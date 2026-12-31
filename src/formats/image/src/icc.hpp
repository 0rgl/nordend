#pragma once

// The colours an image's ICC profile gives its pixels, shown as the sRGB Nordend draws with: a
// phone's Display P3, a camera's Adobe RGB. Read here, by Nordend's own code: profiles made of
// three primaries and three tone curves, what those are. Others (tables for printers, CMYK, grey)
// leave the pixels as they are.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "nordend/picture/image.hpp"

namespace nordend::formats::image::detail {

// Larger profiles are not read: one of three primaries takes some hundred bytes, or a few kB.
inline constexpr std::size_t kMaxIcc = std::size_t{1} << 20U;

// Turns the image from the profile's colours to sRGB, in place. Nothing changes for a profile that
// is sRGB already, or that is not read. For a picture already scaled: it walks every pixel.
void to_srgb(picture::Image& image, std::span<const std::uint8_t> profile);

// The profile in a PNG's iCCP chunk; empty when it has none.
[[nodiscard]] std::vector<std::uint8_t> png_icc(std::span<const std::uint8_t> data);

}  // namespace nordend::formats::image::detail
