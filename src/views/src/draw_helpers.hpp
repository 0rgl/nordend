#pragma once

// Small text and chrome helpers shared by the views.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/text/text.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/theme/syntax.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/views/folder.hpp"

namespace nordend::views {

// Height of the bar above the views (the breadcrumb).
inline constexpr float kTitleHeight = 40.0F;

// A text that arrives as a runtime string (marked core::translatable() where it is made) in the
// user's language; empty stays empty (gettext answers "" with its catalog's header).
inline std::string translated(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const std::string own{text};
    return core::tr(own.c_str());
}

// "P1.ORF" for "Trip/P1.ORF", as search results show names.
inline std::string last_part(std::string_view path) {
    return std::string{path.substr(path.rfind('/') + 1)};
}

// Width of text in logical pixels.
float text_width(ui::Renderer& renderer, std::string_view text, float size);

// Text centered in bounds (with 12 px margins, ellipsized when longer), its top at y.
void draw_centered(ui::Renderer& renderer, std::string_view text, const ui::Rect& bounds, float y,
                   float size, ui::Color color);

void draw_right_aligned(ui::Renderer& renderer, std::string_view text, float right_x, float top_y,
                        float font_size, ui::Color color);

// The mark of a file that may run as a program (issue #17): a dot at the bottom right of its
// icon (the square at x, y, size wide), in dot, ringed in behind (the colour under it) so it
// stands apart from the icon on any theme. Its size follows the icon's, 6 to 12 px.
void draw_run_mark(ui::Renderer& renderer, float x, float y, float size, ui::Color dot,
                   ui::Color behind);

// What an empty folder says in the views.
std::string_view empty_text(const Folder& folder);

// A line's syntax colours as runs for Renderer::draw_text_runs, at opacity alpha.
std::vector<ui::ColorRun> colour_runs(std::span<const text::Span> spans,
                                      const theme::SyntaxColors& colours, float alpha);

// True for control bytes and bidirectional overrides/isolates that can spoof remote text.
[[nodiscard]] bool is_forbidden_control(char32_t cp) noexcept;

// Strips invalid UTF-8, control characters, and bidi overrides from untrusted remote text.
[[nodiscard]] std::string sanitize_untrusted_text(std::string_view text, bool multiline = false);

}  // namespace nordend::views
