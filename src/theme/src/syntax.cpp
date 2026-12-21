#include "nordend/theme/syntax.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <numbers>
#include <optional>

#include "nordend/theme/desktop.hpp"
#include "oklch.hpp"

namespace nordend::theme {
namespace {

static_assert(core::Config::Syntax::kKeys.size() == kSyntaxColors);

// WCAG AA for normal text.
constexpr float kReadable = 4.5F;

// A green for added lines, about 143 degrees in OKLCH, as diff viewers use.
constexpr double kGreenHue = 2.5;
constexpr double kGreenChroma = 0.14;

// Halfway between two colours in OKLCH: lightness and chroma averaged, the hue along the shorter
// arc.
Lch between(Lch a, Lch b) {
    double turn = b.h - a.h;
    if (turn > std::numbers::pi) {
        turn -= 2.0 * std::numbers::pi;
    } else if (turn < -std::numbers::pi) {
        turn += 2.0 * std::numbers::pi;
    }
    return {(a.l + b.l) / 2.0, (a.c + b.c) / 2.0, a.h + (turn / 2.0)};
}

// colour, or the nearest one in lightness (hue and chroma kept as far as sRGB allows) that reads
// on background; away from it, toward white or black, whichever reads better on it.
Color readable(Lch colour, Color background) {
    Color shown = from_lch(colour);
    const Color white = Color::rgb(0xFFFFFF);
    const Color black = Color::rgb(0x000000);
    const double step = contrast(white, background) >= contrast(black, background) ? 0.01 : -0.01;
    for (int i = 0; i < 100 && contrast(shown, background) < kReadable; ++i) {
        colour.l += step;
        shown = from_lch(colour);
    }
    return shown;
}

std::uint32_t hex(Color colour) {
    const auto channel = [](float value) {
        return static_cast<std::uint32_t>(std::lround(std::clamp(value, 0.0F, 1.0F) * 255.0F));
    };
    return (channel(colour.r) << 16U) | (channel(colour.g) << 8U) | channel(colour.b);
}

}  // namespace

Color code_background(const Palette& palette, const core::Config::Syntax& chosen) {
    return chosen.background ? Color::rgb(*chosen.background) : palette.surface_container;
}

SyntaxColors syntax_colors(const Palette& palette, const core::Config::Syntax& chosen) {
    const Color page = code_background(palette, chosen).with_alpha(1.0F);
    const Lch primary = to_lch(palette.primary);
    const Lch secondary = to_lch(palette.secondary);
    const Lch tertiary = to_lch(palette.tertiary);
    const Lch error = to_lch(palette.error);
    const std::array<Lch, kSyntaxColors> made{
        primary,                                              // keyword
        tertiary,                                             // type
        secondary,                                            // string
        between(primary, error),                              // number
        to_lch(palette.on_surface_variant),                   // comment
        between(secondary, tertiary),                         // function
        {.l = primary.l, .c = kGreenChroma, .h = kGreenHue},  // added
        error,                                                // removed
    };
    SyntaxColors colours;
    for (std::size_t i = 0; i < kSyntaxColors; ++i) {
        const std::optional<std::uint32_t>& given = chosen.colours.at(i);
        colours.at(i) = given ? Color::rgb(*given) : readable(made.at(i), page);
    }
    return colours;
}

void paint_code(Palette& palette, const core::Config::Syntax& chosen) {
    palette.code_background = code_background(palette, chosen);
    const Color page = palette.code_background.with_alpha(1.0F);
    palette.code_text = readable(to_lch(palette.on_surface), page);
    palette.code_muted = readable(to_lch(palette.on_surface_variant), page);
    palette.syntax = syntax_colors(palette, chosen);
}

std::vector<SyntaxContrastNote> syntax_contrast_entries(const Palette& palette,
                                                        const core::Config::Syntax& chosen) {
    const Color page = code_background(palette, chosen).with_alpha(1.0F);
    std::vector<SyntaxContrastNote> notes;
    for (std::size_t i = 0; i < kSyntaxColors; ++i) {
        const std::optional<std::uint32_t>& given = chosen.colours.at(i);
        if (!given) {
            continue;
        }
        const float ratio = contrast(Color::rgb(*given), page);
        if (ratio < kReadable) {
            SyntaxContrastNote entry;
            entry.index = i;
            entry.text =
                std::format("syntax.{} #{:06x} on #{:06x}: contrast {:.1f}:1, below {:.1f}:1",
                            core::Config::Syntax::kKeys.at(i), *given, hex(page), ratio, kReadable);
            notes.push_back(std::move(entry));
        }
    }
    return notes;
}

std::vector<std::string> syntax_contrast_notes(const Palette& palette,
                                               const core::Config::Syntax& chosen) {
    std::vector<SyntaxContrastNote> entries = syntax_contrast_entries(palette, chosen);
    std::vector<std::string> notes;
    notes.reserve(entries.size());
    for (SyntaxContrastNote& entry : entries) {
        notes.push_back(std::move(entry.text));
    }
    return notes;
}

}  // namespace nordend::theme
