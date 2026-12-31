#include "icc.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string_view>
#include <zlib.h>

#include "srgb.hpp"

namespace nordend::formats::image::detail {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Curve = std::array<double, 256>;  // a stored value to linear light

constexpr std::size_t kHeader = 128;
constexpr std::size_t kMaxTags = 256;

std::uint32_t u16(Bytes b, std::size_t at) { return (std::uint32_t{b[at]} << 8U) | b[at + 1]; }

std::uint32_t u32(Bytes b, std::size_t at) { return (u16(b, at) << 16U) | u16(b, at + 2); }

double s15f16(Bytes b, std::size_t at) {
    return static_cast<double>(static_cast<std::int32_t>(u32(b, at))) / 65536.0;
}

bool says(Bytes b, std::size_t at, std::string_view text) {
    return b.size() >= at + text.size() &&
           std::equal(text.begin(), text.end(), b.begin() + static_cast<std::ptrdiff_t>(at),
                      [](char a, std::uint8_t c) { return static_cast<std::uint8_t>(a) == c; });
}

// The data of a tag; empty when the profile has none, or it lies outside the profile.
Bytes tag(Bytes profile, std::string_view name) {
    const std::size_t count = std::min<std::size_t>(u32(profile, kHeader), kMaxTags);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t entry = kHeader + 4 + (i * 12);
        if (entry + 12 > profile.size()) {
            break;
        }
        if (says(profile, entry, name)) {
            const std::size_t offset = u32(profile, entry + 4);
            const std::size_t length = u32(profile, entry + 8);
            if (offset > profile.size() || length > profile.size() - offset) {
                break;
            }
            return profile.subspan(offset, length);
        }
    }
    return {};
}

// A tone curve ("curv" or "para"), at each of the 256 values stored.
std::optional<Curve> curve_of(Bytes data) {
    Curve out{};
    if (data.size() < 12) {
        return std::nullopt;
    }
    const auto fill = [&out](const auto& value_at) {
        for (std::size_t i = 0; i < out.size(); ++i) {
            const double value = value_at(static_cast<double>(i) / 255.0);
            out.at(i) = std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 0.0;
        }
        return out;
    };
    if (says(data, 0, "curv")) {
        const std::size_t count = u32(data, 8);
        if (count == 0) {
            return fill([](double x) { return x; });
        }
        if (count > (data.size() - 12) / 2) {
            return std::nullopt;
        }
        if (count == 1) {
            const double gamma = u16(data, 12) / 256.0;
            return fill([gamma](double x) { return std::pow(x, gamma); });
        }
        return fill([&](double x) {
            const double at = x * static_cast<double>(count - 1);
            const auto low = std::min(static_cast<std::size_t>(at), count - 2);
            const double a = u16(data, 12 + (low * 2));
            const double b = u16(data, 14 + (low * 2));
            return (a + ((b - a) * (at - static_cast<double>(low)))) / 65535.0;
        });
    }
    if (says(data, 0, "para")) {
        // y = (a x + b)^g + e from d on, c x + f below it; the types leave some of them out.
        constexpr std::array<std::size_t, 5> kParameters{1, 3, 4, 5, 7};
        const std::size_t type = u16(data, 8);
        if (type >= kParameters.size() || data.size() < 12 + (kParameters.at(type) * 4)) {
            return std::nullopt;
        }
        std::array<double, 7> p{1, 1, 0, 0, 0, 0, 0};
        for (std::size_t i = 0; i < kParameters.at(type); ++i) {
            p.at(i) = s15f16(data, 12 + (i * 4));
        }
        auto [g, a, b, c, d, e, f] = p;
        if (type == 1 || type == 2) {
            // Here the fourth is the constant of both parts, and they meet where a x + b is 0.
            e = f = c;
            c = 0;
            d = a != 0 ? -b / a : 0;
        }
        return fill([=](double x) {
            return x >= d ? std::pow(std::max((a * x) + b, 0.0), g) + e : (c * x) + f;
        });
    }
    return std::nullopt;
}

struct Profile {
    std::array<Curve, 3> curves{};
    std::array<double, 9> matrix{};  // row by row: the profile's linear light to sRGB's
};

std::optional<Profile> read(Bytes data) {
    if (data.size() < kHeader + 4 || data.size() > kMaxIcc || !says(data, 36, "acsp") ||
        !says(data, 16, "RGB ") || !says(data, 20, "XYZ ")) {
        return std::nullopt;
    }
    // HDR (PQ and HLG, as "cicp" numbers them) needs its brightness mapped too: not done here.
    if (const Bytes cicp = tag(data, "cicp");
        cicp.size() >= 12 && (cicp[9] == 16 || cicp[9] == 18)) {
        return std::nullopt;
    }
    constexpr std::array<std::string_view, 3> kPrimaries{"rXYZ", "gXYZ", "bXYZ"};
    constexpr std::array<std::string_view, 3> kCurves{"rTRC", "gTRC", "bTRC"};
    Profile profile;
    for (std::size_t c = 0; c < 3; ++c) {
        const Bytes primary = tag(data, kPrimaries.at(c));
        const std::optional<Curve> curve = curve_of(tag(data, kCurves.at(c)));
        if (primary.size() < 20 || !says(primary, 0, "XYZ ") || !curve) {
            return std::nullopt;
        }
        profile.curves.at(c) = *curve;
        const std::array<double, 3> xyz{s15f16(primary, 8), s15f16(primary, 12),
                                        s15f16(primary, 16)};
        for (std::size_t row = 0; row < 9; row += 3) {
            profile.matrix.at(row + c) = (kD50ToSrgb.at(row) * xyz[0]) +
                                         (kD50ToSrgb.at(row + 1) * xyz[1]) +
                                         (kD50ToSrgb.at(row + 2) * xyz[2]);
        }
    }
    // White stays white, and grey grey, whatever the profile's rounding.
    for (std::size_t row = 0; row < 3; ++row) {
        const std::span<double> of = std::span{profile.matrix}.subspan(row * 3, 3);
        const double sum = of[0] + of[1] + of[2];
        if (sum < 0.5 || sum > 2.0) {
            return std::nullopt;  // its white is not one
        }
        for (double& value : of) {
            value /= sum;
        }
    }
    return profile;
}

// Whether it changes nothing worth a pass over the pixels: most profiles are sRGB's own, in
// numbers rounded a little differently by each program.
bool is_srgb(const Profile& profile) {
    for (std::size_t i = 0; i < 9; ++i) {
        if (std::abs(profile.matrix.at(i) - (i % 4 == 0 ? 1.0 : 0.0)) > 0.004) {
            return false;
        }
    }
    return std::ranges::all_of(profile.curves, [](const Curve& curve) {
        for (std::size_t i = 0; i < curve.size(); ++i) {
            if (std::abs((srgb_encode(curve.at(i)) * 255.0) - static_cast<double>(i)) > 1.0) {
                return false;
            }
        }
        return true;
    });
}

}  // namespace

void to_srgb(picture::Image& image, std::span<const std::uint8_t> profile) {
    const std::optional<Profile> from = read(profile);
    if (!from || is_srgb(*from)) {
        return;
    }
    const std::vector<std::uint8_t> encoded = encode_table();
    // What each stored value adds to red, green and blue, in the table's steps.
    std::array<std::array<std::array<float, 3>, 256>, 3> adds{};
    for (std::size_t c = 0; c < 3; ++c) {
        for (std::size_t value = 0; value < 256; ++value) {
            for (std::size_t row = 0; row < 3; ++row) {
                adds.at(c).at(value).at(row) =
                    static_cast<float>(from->matrix.at((row * 3) + c) *
                                       from->curves.at(c).at(value) * (kCurveSize - 1));
            }
        }
    }
    const auto& [reds, greens, blues] = adds;
    for (std::size_t at = 0; at + 4 <= image.rgba.size(); at += 4) {
        std::uint8_t* const pixel = image.rgba.data() + at;
        const std::array<float, 3>& red = reds[pixel[0]];
        const std::array<float, 3>& green = greens[pixel[1]];
        const std::array<float, 3>& blue = blues[pixel[2]];
        for (std::size_t row = 0; row < 3; ++row) {
            const float light = red[row] + green[row] + blue[row] + 0.5F;
            // Colours sRGB does not have end at its edge.
            pixel[row] = encoded[static_cast<std::size_t>(
                std::clamp(light, 0.0F, static_cast<float>(kCurveSize - 1)))];
        }
    }
}

std::vector<std::uint8_t> png_icc(std::span<const std::uint8_t> data) {
    std::size_t at = 8;  // after the signature
    while (data.size() >= 12 && at <= data.size() - 12) {
        const std::size_t length = u32(data, at);
        if (length > data.size() - at - 12 || says(data, at + 4, "IDAT")) {
            break;  // a profile comes before the pixels
        }
        if (says(data, at + 4, "iCCP")) {
            // A name, a zero, the compression (0: zlib), the profile.
            const Bytes chunk = data.subspan(at + 8, length);
            const auto name = std::ranges::find(chunk, 0);
            const auto skip = static_cast<std::size_t>(name - chunk.begin()) + 2;
            if (skip >= chunk.size() || chunk[skip - 1] != 0) {
                break;
            }
            std::vector<std::uint8_t> profile(kMaxIcc);
            uLongf size = profile.size();
            if (::uncompress(profile.data(), &size, chunk.data() + skip,
                             static_cast<uLong>(chunk.size() - skip)) != Z_OK) {
                break;
            }
            profile.resize(size);
            return profile;
        }
        at += length + 12;
    }
    return {};
}

}  // namespace nordend::formats::image::detail
