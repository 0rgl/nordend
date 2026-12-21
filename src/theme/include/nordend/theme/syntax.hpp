#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>

#include "nordend/core/config.hpp"
#include "nordend/theme/palette.hpp"

// The colours of source code in Quick Look and the info pane (ROADMAP 3b-2), made from the
// palette so that a new theme recolours the code too: keywords in the primary colour, types in
// the tertiary, strings in the secondary, comments in on_surface_variant, removed lines in the
// error colour; numbers, functions and added lines from hues between those (OKLCH). Every colour
// is moved in lightness until it reads on the page the text is drawn on (WCAG AA, 4.5:1):
// surface_container, or [syntax] background. A colour [syntax] gives is drawn as written.
namespace nordend::theme {

[[nodiscard]] Color code_background(const Palette& palette,
                                    const core::Config::Syntax& chosen = {});
[[nodiscard]] SyntaxColors syntax_colors(const Palette& palette,
                                         const core::Config::Syntax& chosen = {});

// The palette's code_background, code_text, code_muted and syntax, from its roles and chosen.
void paint_code(Palette& palette, const core::Config::Syntax& chosen = {});

struct SyntaxContrastNote {
    std::size_t index{0};  // index into core::Config::Syntax::kKeys
    std::string text;
};

// For --check-config: the colours [syntax] gives that read below 4.5:1 on the page, one entry
// each with the key's index in Config::Syntax::kKeys.
[[nodiscard]] std::vector<SyntaxContrastNote> syntax_contrast_entries(
    const Palette& palette, const core::Config::Syntax& chosen);

// For --check-config: the colours [syntax] gives that read below 4.5:1 on the page, one line
// each ("syntax.comment #5c6370 on #282c34: contrast 2.9:1, below 4.5:1").
[[nodiscard]] std::vector<std::string> syntax_contrast_notes(const Palette& palette,
                                                             const core::Config::Syntax& chosen);

}  // namespace nordend::theme
