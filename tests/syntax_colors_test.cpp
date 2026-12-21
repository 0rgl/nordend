#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/config.hpp"
#include "nordend/text/text.hpp"
#include "nordend/theme/desktop.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/theme/syntax.hpp"
#include "nordend/theme/theme.hpp"
#include "temp_dir.hpp"

using nordend::core::Config;
using nordend::test::TempDir;
using nordend::theme::code_background;
using nordend::theme::Color;
using nordend::theme::contrast;
using nordend::theme::desktop_palette;
using nordend::theme::paint_code;
using nordend::theme::Palette;
using nordend::theme::syntax_colors;
using nordend::theme::syntax_contrast_notes;
using nordend::theme::SyntaxColors;
using nordend::theme::Theme;

namespace {

// As in desktop_palette_test.cpp: GNOME's accents, Plasma's, and the hard cases.
constexpr std::array kAccents{
    0x3584E4U, 0x2190A4U, 0x3A944AU, 0xC88800U, 0xED5B00U, 0xE62D42U, 0xD56199U, 0x9141ACU,
    0x6F8396U, 0x3DAEE9U, 0xFFFFFFU, 0x000000U, 0x808080U, 0xFFFF00U, 0x0000FFU,
};

// One step of an 8-bit channel.
constexpr float kClose = 1.0F / 255.0F;

bool same(Color a, Color b) {
    return std::abs(a.r - b.r) <= kClose && std::abs(a.g - b.g) <= kClose &&
           std::abs(a.b - b.b) <= kClose;
}

void every_colour_reads(const Palette& palette) {
    const SyntaxColors colours = syntax_colors(palette);
    for (std::size_t i = 0; i < colours.size(); ++i) {
        CAPTURE(i);
        CHECK(colours.at(i).a == 1.0F);  // opaque
        CHECK(contrast(colours.at(i), palette.surface_container) >= 4.5F);
    }
}

}  // namespace

TEST_CASE("syntax colours: one per style") {
    CHECK(nordend::theme::kSyntaxColors == nordend::text::kStyleCount);
}

TEST_CASE("syntax colours: Noctalia's palette as it is, every colour readable") {
    const Palette noctalia;
    every_colour_reads(noctalia);
    const SyntaxColors colours = syntax_colors(noctalia);
    // Its colours read already: kept as they are.
    CHECK(same(colours.at(0), noctalia.primary));    // keyword
    CHECK(same(colours.at(1), noctalia.tertiary));   // type
    CHECK(same(colours.at(2), noctalia.secondary));  // string
    CHECK(same(colours.at(7), noctalia.error));      // removed
    // Keywords, types, strings, comments and numbers apart.
    for (std::size_t a = 0; a < 5; ++a) {
        for (std::size_t b = a + 1; b < 5; ++b) {
            CAPTURE(std::format("{} {}", a, b));
            CHECK_FALSE(same(colours.at(a), colours.at(b)));
        }
    }
}

TEST_CASE("syntax colours: readable on every desktop palette, dark and light") {
    for (const bool dark : {true, false}) {
        for (const std::uint32_t accent : kAccents) {
            CAPTURE(std::format("#{:06x} {}", accent, dark ? "dark" : "light"));
            every_colour_reads(desktop_palette({.dark = dark, .accent = Color::rgb(accent)}));
        }
    }
}

TEST_CASE("syntax colours: a palette whose colours do not read on its page is mended") {
    Palette bad;
    bad.surface_container = Color::rgb(0x202020);
    bad.primary = Color::rgb(0x202020);  // the page's own colour
    bad.secondary = Color::rgb(0x252530);
    bad.tertiary = Color::rgb(0x1A1A1A);
    bad.error = Color::rgb(0x400000);
    bad.on_surface_variant = Color::rgb(0x303030);
    every_colour_reads(bad);
    Palette light = bad;
    light.surface_container = Color::rgb(0xF0F0F0);
    light.primary = Color::rgb(0xFFFF80);
    light.secondary = Color::rgb(0xE0E0FF);
    light.tertiary = Color::rgb(0xFFFFFF);
    light.error = Color::rgb(0xFFC0C0);
    light.on_surface_variant = Color::rgb(0xD0D0D0);
    every_colour_reads(light);
}

TEST_CASE("syntax colours: [syntax] colours drawn as written, the others read on its background") {
    const Palette palette;
    Config::Syntax chosen;
    chosen.colours.at(4) = 0x2A2A40U;  // comment: hardly readable on the page, kept anyway
    chosen.colours.at(0) = 0xC678DDU;  // keyword
    CHECK(same(code_background(palette, chosen), palette.surface_container));
    SyntaxColors colours = syntax_colors(palette, chosen);
    CHECK(same(colours.at(4), Color::rgb(0x2A2A40)));
    CHECK(same(colours.at(0), Color::rgb(0xC678DD)));
    CHECK(same(colours.at(1), syntax_colors(palette).at(1)));

    // A light page: the palette's colours made darker until they read on it.
    chosen.background = 0xFAFAFAU;
    CHECK(same(code_background(palette, chosen), Color::rgb(0xFAFAFA)));
    colours = syntax_colors(palette, chosen);
    CHECK(same(colours.at(4), Color::rgb(0x2A2A40)));
    for (const std::size_t made : {1U, 2U, 3U, 5U, 6U, 7U}) {
        CAPTURE(made);
        CHECK(contrast(colours.at(made), Color::rgb(0xFAFAFA)) >= 4.5F);
    }
}

TEST_CASE("syntax colours: --check-config notes the given colours below 4.5:1") {
    const Palette palette;
    Config::Syntax chosen;
    CHECK(syntax_contrast_notes(palette, chosen).empty());
    chosen.colours.at(0) = 0xFFFFFFU;  // keyword: reads
    chosen.colours.at(4) = 0x5C6370U;  // comment
    chosen.background = 0x282C34U;
    const std::vector<std::string> notes = syntax_contrast_notes(palette, chosen);
    REQUIRE(notes.size() == 1);
    CHECK(notes[0] == "syntax.comment #5c6370 on #282c34: contrast 2.3:1, below 4.5:1");
    chosen.background.reset();  // the palette's page
    REQUIRE(syntax_contrast_notes(palette, chosen).size() == 1);
    CHECK(
        syntax_contrast_notes(palette, chosen)[0].starts_with("syntax.comment #5c6370 on #11112d"));

    const auto entries = nordend::theme::syntax_contrast_entries(palette, chosen);
    REQUIRE(entries.size() == 1);
    CHECK(entries.at(0).index == 4);
    CHECK(entries.at(0).text.starts_with("syntax.comment #5c6370 on #11112d"));
}

TEST_CASE("syntax colours: Theme paints them into its palette, [syntax] followed live") {
    const TempDir dir;
    Theme theme{dir.path / "colors.toml", {}};
    CHECK(same(theme.palette().code_background, theme.palette().surface_container));
    CHECK(same(theme.palette().syntax.at(0), syntax_colors(theme.palette()).at(0)));
    int changes = 0;
    theme.set_change_handler([&] { ++changes; });
    Config::Syntax chosen;
    chosen.colours.at(2) = 0x98C379U;
    chosen.background = 0x21252BU;
    theme.set_syntax(chosen);
    CHECK(changes == 1);
    CHECK(same(theme.palette().syntax.at(2), Color::rgb(0x98C379)));
    CHECK(same(theme.palette().code_background, Color::rgb(0x21252B)));
    theme.set_syntax(chosen);  // the same again: nothing to redraw
    CHECK(changes == 1);
    theme.set_syntax({});
    CHECK(changes == 2);
    CHECK(same(theme.palette().code_background, theme.palette().surface_container));

    // A new palette keeps them.
    theme.set_syntax(chosen);
    dir.write("colors.toml", "[colors]\nprimary = \"#112233\"\n");
    theme.reload();
    CHECK(same(theme.palette().syntax.at(2), Color::rgb(0x98C379)));
    CHECK(same(theme.palette().code_background, Color::rgb(0x21252B)));
}

TEST_CASE("syntax colours: the plain text and line numbers read on a page of one's own") {
    Palette dark;  // light text, made for a dark page
    Config::Syntax chosen;
    chosen.background = 0xFAFAFAU;
    paint_code(dark, chosen);
    CHECK(same(dark.code_background, Color::rgb(0xFAFAFA)));
    CHECK(contrast(dark.code_text, Color::rgb(0xFAFAFA)) >= 4.5F);
    CHECK(contrast(dark.code_muted, Color::rgb(0xFAFAFA)) >= 4.5F);
    // On the palette's own page they stay as they are.
    Palette usual;
    paint_code(usual);
    CHECK(same(usual.code_background, usual.surface_container));
    CHECK(same(usual.code_text, usual.on_surface));
    CHECK(same(usual.code_muted, usual.on_surface_variant));
}

TEST_CASE("syntax colours: on a mid grey page of one's own, darker where black reads better") {
    for (const std::uint32_t grey : {0x787878U, 0x7A7A7AU, 0x7E7E7EU, 0x808080U, 0x707070U}) {
        CAPTURE(std::format("#{:06x}", grey));
        Palette palette;
        Config::Syntax chosen;
        chosen.background = grey;
        paint_code(palette, chosen);
        const Color page = Color::rgb(grey);
        for (const Color colour : palette.syntax) {
            CHECK(contrast(colour, page) >= 4.5F);
        }
        CHECK(contrast(palette.code_text, page) >= 4.5F);
        CHECK(contrast(palette.code_muted, page) >= 4.5F);
    }
}
