#include "srgb.hpp"

#include <algorithm>
#include <cmath>

namespace nordend::formats::image {

double srgb_encode(double linear) {
    return linear <= 0.0031308 ? linear * 12.92 : (1.055 * std::pow(linear, 1.0 / 2.4)) - 0.055;
}

std::vector<std::uint8_t> encode_table() {
    std::vector<std::uint8_t> out(kCurveSize);
    for (std::size_t i = 0; i < kCurveSize; ++i) {
        const double v = srgb_encode(static_cast<double>(i) / static_cast<double>(kCurveSize - 1));
        out[i] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
    }
    return out;
}

double srgb_decode(double encoded) {
    return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
}

}  // namespace nordend::formats::image
