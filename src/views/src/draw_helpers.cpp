#include "draw_helpers.hpp"

#include <algorithm>
#include <cstddef>

#include "nordend/core/utf8.hpp"

namespace nordend::views {

float text_width(ui::Renderer& renderer, std::string_view text, float size) {
    return renderer.fonts().layout(text, size, renderer.scale()).width / renderer.scale();
}

void draw_centered(ui::Renderer& renderer, std::string_view text, const ui::Rect& bounds, float y,
                   float size, ui::Color color) {
    if (text.empty()) {
        return;
    }
    const float max = bounds.width - 24.0F;
    const float width = std::min(text_width(renderer, text, size), max);
    renderer.draw_text(text, bounds.x + ((bounds.width - width) / 2.0F), y, size, color,
                       std::max(1.0F, max), ui::Ellipsis::middle);
}

void draw_right_aligned(ui::Renderer& renderer, std::string_view text, float right_x, float top_y,
                        float font_size, ui::Color color) {
    renderer.draw_text(text, right_x - text_width(renderer, text, font_size), top_y, font_size,
                       color);
}

std::string_view empty_text(const Folder& folder) {
    if (folder.is_search()) {
        return core::tr("No matches");
    }
    if (folder.is_phone_root()) {
        return folder.phone_confirmed()
                   ? core::tr("Unlock the phone and allow file transfer, then press F5")
                   : std::string_view{};
    }
    return core::tr("Empty folder");
}

std::vector<ui::ColorRun> colour_runs(std::span<const text::Span> spans,
                                      const theme::SyntaxColors& colours, float alpha) {
    std::vector<ui::ColorRun> runs;
    runs.reserve(spans.size());
    for (const text::Span& span : spans) {
        runs.push_back(
            {.start = span.start,
             .end = span.start + span.length,
             .color = colours.at(static_cast<std::size_t>(span.style)).with_alpha(alpha)});
    }
    return runs;
}

void draw_run_mark(ui::Renderer& renderer, float x, float y, float size, ui::Color dot,
                   ui::Color behind) {
    const float ring = 1.5F;
    const float diameter = std::clamp(size * 0.32F, 6.0F, 12.0F);
    // Its centre a quarter of itself inside the icon's corner: on the edge of the glyph, not on it.
    const float centre_x = x + size - (diameter / 4.0F);
    const float centre_y = y + size - (diameter / 4.0F);
    const float outer = diameter + (2.0F * ring);
    renderer.draw_box({centre_x - (outer / 2.0F), centre_y - (outer / 2.0F), outer, outer},
                      {.fill = dot,
                       .radius = ui::Corners::all(outer / 2.0F),
                       .border_width = ring,
                       .border = behind});
}

bool is_forbidden_control(char32_t cp) noexcept {
    return (cp < 0x20U) || (cp >= 0x7FU && cp <= 0x9FU) || cp == 0x061CU || cp == 0x200EU ||
           cp == 0x200FU || (cp >= 0x202AU && cp <= 0x202EU) || (cp >= 0x2066U && cp <= 0x2069U);
}

std::string sanitize_untrusted_text(std::string_view text, bool multiline) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t cp = core::next_utf8_codepoint(text, at);
        if (multiline && cp == '\n') {
            out.push_back('\n');
        } else if (multiline && cp == '\t') {
            out.append("    ");
        } else if (cp <= 0x10FFFFU && !is_forbidden_control(cp)) {
            out.append(text.substr(start, at - start));
        }
    }
    return out;
}

}  // namespace nordend::views
