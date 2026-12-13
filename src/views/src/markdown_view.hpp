#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "nordend/text/text.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/geometry.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"

namespace nordend::views {

// Cached layout and renderer for a parsed MarkdownDocument inside Quick Look.
// Re-lays out only when the document pointer, available width or display scale changes.
class MarkdownView {
public:
    void clear();

    // Lays out doc for content_width (logical pixels) if needed, and returns total content height.
    float ensure_layout(ui::Renderer& renderer, const text::MarkdownDocument& doc,
                        float content_width);

    // Draws only the elements intersecting [offset, offset + viewport.height].
    void draw(ui::Renderer& renderer, const ui::Rect& viewport, float offset,
              const text::MarkdownDocument& doc, const theme::Palette& palette, float fade) const;

    // Number of cached word widths (tests).
    [[nodiscard]] std::size_t word_cache_size() const noexcept { return word_widths_.size(); }

private:
    static constexpr std::size_t kMaxWordCacheEntries = 8192;
    static constexpr std::size_t kMaxWordCacheBytes = std::size_t{512} * 1024;

    struct WordKey {
        std::string text;
        ui::Typeface typeface{ui::Typeface::proportional};
        std::uint16_t size_tenths{0};
    };

    struct WordKeyView {
        std::string_view text;
        ui::Typeface typeface{ui::Typeface::proportional};
        std::uint16_t size_tenths{0};
    };

    struct WordKeyHash {
        using is_transparent = void;  // NOLINT(readability-identifier-naming): the standard's name

        std::size_t operator()(const WordKeyView& k) const noexcept {
            std::size_t h = std::hash<std::string_view>{}(k.text);
            h ^= (static_cast<std::size_t>(k.typeface) * std::size_t{0x9E3779B9U}) + (h << 6U) +
                 (h >> 2U);
            h ^= (static_cast<std::size_t>(k.size_tenths) * std::size_t{0x9E3779B9U}) + (h << 6U) +
                 (h >> 2U);
            return h;
        }

        std::size_t operator()(const WordKey& k) const noexcept {
            return (*this)(WordKeyView{k.text, k.typeface, k.size_tenths});
        }
    };

    struct WordKeyEq {
        using is_transparent = void;  // NOLINT(readability-identifier-naming): the standard's name

        bool operator()(const WordKey& a, const WordKey& b) const noexcept {
            return a.typeface == b.typeface && a.size_tenths == b.size_tenths && a.text == b.text;
        }

        bool operator()(const WordKey& a, const WordKeyView& b) const noexcept {
            return a.typeface == b.typeface && a.size_tenths == b.size_tenths && a.text == b.text;
        }

        bool operator()(const WordKeyView& a, const WordKey& b) const noexcept {
            return a.typeface == b.typeface && a.size_tenths == b.size_tenths && a.text == b.text;
        }
    };

    void clear_layout();
    void clear_word_cache();
    float measure_cached(ui::Renderer& renderer, std::string_view piece, float size,
                         ui::Typeface typeface);

    struct PositionedRun {
        std::string text;
        text::InlineStyle style{text::InlineStyle::plain};
        ui::Typeface typeface{ui::Typeface::proportional};
        float x{0.0F};
        float width{0.0F};
        float size{14.0F};
    };

    struct TextLine {
        float y{0.0F};
        float height{0.0F};
        float baseline_shift{0.0F};
        bool muted{false};
        std::vector<PositionedRun> runs;
    };

    struct Rule {
        float x{0.0F};
        float y{0.0F};
        float width{0.0F};
        bool subtle{false};
    };

    struct QuoteBar {
        float x{0.0F};
        float y{0.0F};
        float height{0.0F};
    };

    struct ListMarker {
        std::string text;
        float x{0.0F};
        float y{0.0F};
        float size{14.0F};
    };

    struct Checkbox {
        float x{0.0F};
        float y{0.0F};
        bool checked{false};
    };

    struct CodeBox {
        std::size_t block_index{0};
        float x{0.0F};
        float y{0.0F};
        float width{0.0F};
        float height{0.0F};
        float text_y{0.0F};
        float line_height{19.0F};
    };

    struct TableBox {
        float x{0.0F};
        float y{0.0F};
        float width{0.0F};
        float height{0.0F};
        float header_height{0.0F};
        std::vector<float> col_x;  // internal column dividers (relative to viewport.x)
        std::vector<float> row_y;  // row tops (relative to content top)
        std::vector<float> row_h;
    };

    const text::MarkdownDocument* doc_{nullptr};
    const ui::FontSystem* fonts_{nullptr};
    float width_{0.0F};
    float scale_{0.0F};
    float total_height_{0.0F};

    std::unordered_map<WordKey, float, WordKeyHash, WordKeyEq> word_widths_;
    std::size_t word_cache_bytes_{0};

    std::vector<TextLine> lines_;
    std::vector<Rule> rules_;
    std::vector<QuoteBar> quote_bars_;
    std::vector<ListMarker> markers_;
    std::vector<Checkbox> checkboxes_;
    std::vector<CodeBox> code_boxes_;
    std::vector<TableBox> table_boxes_;
};

}  // namespace nordend::views
