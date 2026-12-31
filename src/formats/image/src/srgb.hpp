#pragma once

// The way to the sRGB Nordend draws with, from any colours: a DNG's (dng/) or an ICC profile's
// (icc.hpp).

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nordend::formats::image {

// XYZ (D50) to linear sRGB, Bradford-adapted to sRGB's D65; row by row.
inline constexpr std::array<double, 9> kD50ToSrgb{3.1338561,  -1.6168667, -0.4906146,
                                                  -0.9787684, 1.9161415,  0.0334540,
                                                  0.0719453,  -0.2289914, 1.4052427};

// Linear light to a value as sRGB stores it, and back; 0 to 1.
[[nodiscard]] double srgb_encode(double linear);
[[nodiscard]] double srgb_decode(double encoded);

// Linear light in steps of 1/16383 to 8-bit sRGB.
inline constexpr std::size_t kCurveSize = 16384;
[[nodiscard]] std::vector<std::uint8_t> encode_table();

}  // namespace nordend::formats::image
