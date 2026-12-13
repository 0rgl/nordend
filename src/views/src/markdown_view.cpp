#include "markdown_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "draw_helpers.hpp"

namespace nordend::views {
namespace {

constexpr float kBodySize = 14.0F;
constexpr float kBodyLineHeight = 22.0F;
constexpr float kCodeSize = 12.5F;
constexpr float kCodeLineHeight = 19.0F;
constexpr float kCodePadX = 14.0F;
constexpr float kCodePadY = 12.0F;
constexpr float kInlineCodePad = 4.0F;
constexpr float kBlockGap = 10.0F;
constexpr float kListIndentStep = 20.0F;
constexpr float kListMarkerGap = 22.0F;
constexpr float kQuoteBarWidth = 3.0F;
constexpr float kQuoteStep = 14.0F;
constexpr float kCheckboxSize = 12.0F;
constexpr float kTableCellPadX = 10.0F;
constexpr float kTableCellPadY = 6.0F;
constexpr float kTableMinCol = 48.0F;

constexpr std::array<float, 6> kHeadingSizes{24.0F, 20.0F, 17.0F, 15.0F, 14.0F, 13.0F};
constexpr std::array<float, 6> kHeadingLineHeights{32.0F, 28.0F, 24.0F, 22.0F, 21.0F, 20.0F};
constexpr std::array<float, 6> kHeadingTopGaps{18.0F, 16.0F, 14.0F, 12.0F, 10.0F, 10.0F};

bool is_utf8_continuation(char c) noexcept {
    return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
}

std::size_t next_utf8_char(std::string_view text, std::size_t pos) noexcept {
    if (pos >= text.size()) {
        return text.size();
    }
    ++pos;
    while (pos < text.size() && is_utf8_continuation(text[pos])) {
        ++pos;
    }
    return pos;
}

ui::Typeface typeface_for(text::InlineStyle style, bool heading_bold) noexcept {
    if (style == text::InlineStyle::code) {
        return ui::Typeface::monospace;
    }
    if (heading_bold) {
        if (style == text::InlineStyle::italic || style == text::InlineStyle::bold_italic) {
            return ui::Typeface::bold_italic;
        }
        return ui::Typeface::bold;
    }
    switch (style) {
        case text::InlineStyle::bold:
            return ui::Typeface::bold;
        case text::InlineStyle::italic:
            return ui::Typeface::italic;
        case text::InlineStyle::bold_italic:
            return ui::Typeface::bold_italic;
        case text::InlineStyle::code:
            return ui::Typeface::monospace;
        case text::InlineStyle::plain:
        case text::InlineStyle::link:
            return ui::Typeface::proportional;
    }
    return ui::Typeface::proportional;
}

using MeasureFn = std::function<float(std::string_view, float, ui::Typeface)>;

float run_size_for(text::InlineStyle style, float base_size) noexcept {
    if (style == text::InlineStyle::code) {
        return std::max(11.0F, base_size - 1.5F);
    }
    return base_size;
}

// One wrapped line before positioning into final coordinates.
struct WrappedRun {
    std::string text;
    text::InlineStyle style{text::InlineStyle::plain};
    ui::Typeface typeface{ui::Typeface::proportional};
    float x{0.0F};
    float width{0.0F};
    float size{kBodySize};
};

struct WrappedLine {
    std::vector<WrappedRun> runs;
    float width{0.0F};
};

// Breaks a single overly long word into UTF-8 chunks that each fit within max_width via binary
// search over UTF-8 codepoint boundaries (O(log n) layout queries).
std::size_t fit_prefix(const MeasureFn& measure, std::string_view word, float size,
                       ui::Typeface typeface, float max_width) {
    std::vector<std::size_t> stops;
    stops.reserve(word.size());
    std::size_t pos = 0;
    while (pos < word.size()) {
        pos = next_utf8_char(word, pos);
        stops.push_back(pos);
    }
    if (stops.size() <= 1) {
        return stops.empty() ? 0 : stops.front();
    }
    std::size_t lo = 0;
    std::size_t hi = stops.size() - 1;
    while (lo < hi) {
        const std::size_t mid = lo + ((hi - lo + 1) / 2);
        if (measure(word.substr(0, stops[mid]), size, typeface) <= max_width) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return stops[lo];
}

std::vector<WrappedLine> wrap_inlines(const MeasureFn& measure,
                                      std::span<const text::InlineRun> runs, float base_size,
                                      bool heading_bold, float max_width) {
    const float limit = std::max(24.0F, max_width);
    std::vector<WrappedLine> out;
    out.emplace_back();
    float cursor_x = 0.0F;

    const auto start_new_line = [&] {
        out.back().width = cursor_x;
        out.emplace_back();
        cursor_x = 0.0F;
    };

    const auto append_piece = [&](std::string_view piece, text::InlineStyle style,
                                  ui::Typeface typeface, float size, float width) {
        if (piece.empty()) {
            return;
        }
        auto& line_runs = out.back().runs;
        if (!line_runs.empty() && line_runs.back().style == style &&
            line_runs.back().typeface == typeface && style != text::InlineStyle::code) {
            line_runs.back().text.append(piece);
            line_runs.back().width += width;
        } else {
            line_runs.push_back({.text = std::string{piece},
                                 .style = style,
                                 .typeface = typeface,
                                 .x = cursor_x,
                                 .width = width,
                                 .size = size});
        }
        cursor_x += width;
    };

    for (const text::InlineRun& run : runs) {
        const ui::Typeface typeface = typeface_for(run.style, heading_bold);
        const float size = run_size_for(run.style, base_size);
        if (run.style == text::InlineStyle::code) {
            const float pad = 2.0F * kInlineCodePad;
            std::string_view rest = run.text;
            while (!rest.empty()) {
                const float text_w = measure(rest, size, typeface);
                if (cursor_x > 0.0F && cursor_x + text_w + pad > limit) {
                    start_new_line();
                }
                if (text_w + pad <= limit) {
                    append_piece(rest, run.style, typeface, size, text_w + pad);
                    break;
                }
                const std::size_t take =
                    fit_prefix(measure, rest, size, typeface, std::max(12.0F, limit - pad));
                const std::string_view part = rest.substr(0, take);
                const float part_w = measure(part, size, typeface);
                append_piece(part, run.style, typeface, size, part_w + pad);
                rest.remove_prefix(take);
                if (!rest.empty()) {
                    start_new_line();
                }
            }
            continue;
        }

        std::string_view rest = run.text;
        while (!rest.empty()) {
            // Split into leading spaces or a non-space token.
            std::size_t token_end = 0;
            if (rest.front() == ' ') {
                while (token_end < rest.size() && rest[token_end] == ' ') {
                    ++token_end;
                }
                const std::string_view spaces = rest.substr(0, token_end);
                rest.remove_prefix(token_end);
                if (cursor_x == 0.0F) {
                    continue;  // drop leading spaces at line start
                }
                const float w = measure(spaces, size, typeface);
                if (cursor_x + w > limit) {
                    start_new_line();
                    continue;
                }
                append_piece(spaces, run.style, typeface, size, w);
                continue;
            }
            while (token_end < rest.size() && rest[token_end] != ' ') {
                ++token_end;
            }
            std::string_view word = rest.substr(0, token_end);
            rest.remove_prefix(token_end);
            const float word_w = measure(word, size, typeface);
            if (cursor_x > 0.0F && cursor_x + word_w > limit) {
                start_new_line();
            }
            if (word_w <= limit) {
                append_piece(word, run.style, typeface, size, word_w);
                continue;
            }
            while (!word.empty()) {
                const std::size_t take = fit_prefix(measure, word, size, typeface, limit);
                const std::string_view part = word.substr(0, take);
                const float part_w = measure(part, size, typeface);
                append_piece(part, run.style, typeface, size, part_w);
                word.remove_prefix(take);
                if (!word.empty()) {
                    start_new_line();
                }
            }
        }
    }
    out.back().width = cursor_x;
    return out;
}

float natural_inlines_width(const MeasureFn& measure, std::span<const text::InlineRun> runs,
                            float base_size, bool heading_bold) {
    float total = 0.0F;
    for (const text::InlineRun& run : runs) {
        const ui::Typeface typeface = typeface_for(run.style, heading_bold);
        const float size = run_size_for(run.style, base_size);
        total += measure(run.text, size, typeface);
        if (run.style == text::InlineStyle::code) {
            total += 2.0F * kInlineCodePad;
        }
    }
    return total;
}

}  // namespace

void MarkdownView::clear_layout() {
    total_height_ = 0.0F;
    lines_.clear();
    rules_.clear();
    quote_bars_.clear();
    markers_.clear();
    checkboxes_.clear();
    code_boxes_.clear();
    table_boxes_.clear();
}

void MarkdownView::clear_word_cache() {
    word_widths_.clear();
    word_widths_.rehash(0);
    word_cache_bytes_ = 0;
}

void MarkdownView::clear() {
    doc_ = nullptr;
    fonts_ = nullptr;
    width_ = 0.0F;
    scale_ = 0.0F;
    clear_layout();
    clear_word_cache();
}

float MarkdownView::measure_cached(ui::Renderer& renderer, std::string_view piece, float size,
                                   ui::Typeface typeface) {
    if (piece.empty()) {
        return 0.0F;
    }
    const auto size_tenths =
        static_cast<std::uint16_t>(std::clamp(std::lround(size * 10.0F), 0L, 65535L));
    const WordKeyView view{.text = piece, .typeface = typeface, .size_tenths = size_tenths};
    if (const auto it = word_widths_.find(view); it != word_widths_.end()) {
        return it->second;
    }
    const float scale = renderer.scale();
    const float width =
        renderer.fonts().layout(piece, size, scale, 0.0F, ui::Ellipsis::end, typeface).width /
        scale;
    if (piece.size() <= 512 && word_widths_.size() < kMaxWordCacheEntries &&
        piece.size() <= kMaxWordCacheBytes - word_cache_bytes_) {
        word_widths_.emplace(
            WordKey{.text = std::string{piece}, .typeface = typeface, .size_tenths = size_tenths},
            width);
        word_cache_bytes_ += piece.size();
    }
    return width;
}

float MarkdownView::ensure_layout(ui::Renderer& renderer, const text::MarkdownDocument& doc,
                                  float content_width) {
    const float safe_width = std::max(80.0F, content_width);
    const float scale = renderer.scale();
    const ui::FontSystem* const fonts = &renderer.fonts();
    const bool same_env = doc_ == &doc && fonts_ == fonts && std::abs(scale_ - scale) < 0.001F;
    if (same_env && std::abs(width_ - safe_width) < 0.5F) {
        return total_height_;
    }
    clear_layout();
    if (!same_env) {
        clear_word_cache();
    }
    doc_ = &doc;
    fonts_ = fonts;
    width_ = safe_width;
    scale_ = scale;

    const MeasureFn measure = [&](std::string_view piece, float size, ui::Typeface typeface) {
        return measure_cached(renderer, piece, size, typeface);
    };

    float y = 0.0F;
    const auto push_wrapped =
        [&](const std::vector<WrappedLine>& wrapped, float left_x, float line_h, float base_size,
            bool muted, float align_room = 0.0F, text::TableAlign align = text::TableAlign::left) {
            const float baseline_shift = (line_h - (base_size * 1.2F)) / 2.0F;
            for (const WrappedLine& line : wrapped) {
                float shift_x = left_x;
                if (align_room > 0.0F) {
                    if (align == text::TableAlign::center) {
                        shift_x += std::max(0.0F, (align_room - line.width) / 2.0F);
                    } else if (align == text::TableAlign::right) {
                        shift_x += std::max(0.0F, align_room - line.width);
                    }
                }
                TextLine out_line;
                out_line.y = y;
                out_line.height = line_h;
                out_line.baseline_shift = baseline_shift;
                out_line.muted = muted;
                out_line.runs.reserve(line.runs.size());
                for (const WrappedRun& r : line.runs) {
                    out_line.runs.push_back({.text = r.text,
                                             .style = r.style,
                                             .typeface = r.typeface,
                                             .x = shift_x + r.x,
                                             .width = r.width,
                                             .size = r.size});
                }
                lines_.push_back(std::move(out_line));
                y += line_h;
            }
        };

    for (std::size_t bi = 0; bi < doc.blocks.size(); ++bi) {
        const text::MarkdownBlock& block = doc.blocks[bi];
        switch (block.kind) {
            case text::BlockKind::heading: {
                const std::size_t lvl = std::clamp<std::size_t>(block.level, 1, 6) - 1;
                if (bi > 0) {
                    y += kHeadingTopGaps.at(lvl);
                }
                const float size = kHeadingSizes.at(lvl);
                const float line_h = kHeadingLineHeights.at(lvl);
                const std::vector<WrappedLine> wrapped =
                    wrap_inlines(measure, block.inlines, size, true, safe_width);
                push_wrapped(wrapped, 0.0F, line_h, size, lvl == 5);
                if (lvl <= 1) {
                    y += 4.0F;
                    rules_.push_back({.x = 0.0F, .y = y, .width = safe_width, .subtle = true});
                    y += 1.0F;
                }
                y += kBlockGap;
                break;
            }
            case text::BlockKind::paragraph: {
                const std::vector<WrappedLine> wrapped =
                    wrap_inlines(measure, block.inlines, kBodySize, false, safe_width);
                push_wrapped(wrapped, 0.0F, kBodyLineHeight, kBodySize, false);
                y += kBlockGap;
                break;
            }
            case text::BlockKind::list_item: {
                const float indent = static_cast<float>(block.level) * kListIndentStep;
                const float marker_x = indent;
                float text_left = indent + kListMarkerGap;
                const float baseline_shift = (kBodyLineHeight - (kBodySize * 1.2F)) / 2.0F;
                if (block.task != text::TaskState::none) {
                    checkboxes_.push_back({.x = marker_x + 2.0F,
                                           .y = y + ((kBodyLineHeight - kCheckboxSize) / 2.0F),
                                           .checked = block.task == text::TaskState::checked});
                } else {
                    std::string bullet = block.marker;
                    if (bullet == "•") {
                        if (block.level == 1) {
                            bullet = "◦";
                        } else if (block.level >= 2) {
                            bullet = "▪";
                        }
                    } else {
                        const float mw = measure(bullet, kBodySize, ui::Typeface::proportional);
                        text_left = std::max(text_left, indent + mw + 8.0F);
                    }
                    markers_.push_back({.text = std::move(bullet),
                                        .x = marker_x,
                                        .y = y + baseline_shift,
                                        .size = kBodySize});
                }
                const float room = std::max(40.0F, safe_width - text_left);
                const std::vector<WrappedLine> wrapped =
                    wrap_inlines(measure, block.inlines, kBodySize, false, room);
                push_wrapped(wrapped, text_left, kBodyLineHeight, kBodySize, false);
                const bool next_is_list = bi + 1 < doc.blocks.size() &&
                                          doc.blocks[bi + 1].kind == text::BlockKind::list_item;
                y += next_is_list ? 4.0F : kBlockGap;
                break;
            }
            case text::BlockKind::blockquote: {
                const std::size_t depth =
                    std::clamp<std::size_t>(block.level, 1, text::kMaxMarkdownNesting);
                const float text_left = static_cast<float>(depth) * kQuoteStep;
                const float room = std::max(40.0F, safe_width - text_left);
                const float start_y = y;
                const std::vector<WrappedLine> wrapped =
                    wrap_inlines(measure, block.inlines, kBodySize, false, room);
                push_wrapped(wrapped, text_left, kBodyLineHeight, kBodySize, true);
                const float block_h = std::max(kBodyLineHeight, y - start_y);
                for (std::size_t d = 0; d < depth; ++d) {
                    quote_bars_.push_back(
                        {.x = static_cast<float>(d) * kQuoteStep, .y = start_y, .height = block_h});
                }
                y += kBlockGap;
                break;
            }
            case text::BlockKind::code_block: {
                const std::size_t count = std::max<std::size_t>(1, block.code_lines.size());
                const float label_extra = block.marker.empty() ? 0.0F : 16.0F;
                const float box_h = (2.0F * kCodePadY) + label_extra +
                                    (static_cast<float>(count) * kCodeLineHeight);
                code_boxes_.push_back({.block_index = bi,
                                       .x = 0.0F,
                                       .y = y,
                                       .width = safe_width,
                                       .height = box_h,
                                       .text_y = y + kCodePadY + label_extra,
                                       .line_height = kCodeLineHeight});
                y += box_h + kBlockGap;
                break;
            }
            case text::BlockKind::rule: {
                y += 8.0F;
                rules_.push_back({.x = 0.0F, .y = y, .width = safe_width, .subtle = false});
                y += 1.0F + 12.0F;
                break;
            }
            case text::BlockKind::table: {
                const std::size_t cols = block.alignments.size();
                if (cols == 0 || block.table_rows.empty()) {
                    break;
                }
                std::vector<float> col_widths(cols, kTableMinCol);
                for (std::size_t r = 0; r < block.table_rows.size(); ++r) {
                    const bool header = r == 0;
                    for (std::size_t c = 0; c < cols && c < block.table_rows[r].size(); ++c) {
                        const float nat = natural_inlines_width(measure, block.table_rows[r][c],
                                                                kBodySize - 1.0F, header) +
                                          (2.0F * kTableCellPadX);
                        col_widths[c] = std::max(col_widths[c], nat);
                    }
                }
                float sum = 0.0F;
                for (const float w : col_widths) {
                    sum += w;
                }
                if (sum > safe_width && sum > 0.0F) {
                    const float ratio = safe_width / sum;
                    for (float& w : col_widths) {
                        w = std::max(28.0F, w * ratio);
                    }
                    sum = 0.0F;
                    for (const float w : col_widths) {
                        sum += w;
                    }
                    if (sum > safe_width) {
                        const float equal = safe_width / static_cast<float>(cols);
                        std::ranges::fill(col_widths, equal);
                        sum = safe_width;
                    }
                }

                TableBox tbl;
                tbl.x = 0.0F;
                tbl.y = y;
                tbl.width = std::min(sum, safe_width);
                tbl.col_x.reserve(cols - 1);
                float col_pos = 0.0F;
                std::vector<float> col_left(cols, 0.0F);
                for (std::size_t c = 0; c < cols; ++c) {
                    col_left[c] = col_pos;
                    if (c > 0) {
                        tbl.col_x.push_back(col_pos);
                    }
                    col_pos += col_widths[c];
                }

                const float cell_size = kBodySize - 1.0F;
                const float cell_line_h = 20.0F;
                tbl.row_y.reserve(block.table_rows.size());
                tbl.row_h.reserve(block.table_rows.size());
                for (std::size_t r = 0; r < block.table_rows.size(); ++r) {
                    const bool header = r == 0;
                    const float row_top = y;
                    float row_content_h = cell_line_h;
                    std::vector<std::vector<WrappedLine>> wrapped_cells;
                    wrapped_cells.reserve(cols);
                    for (std::size_t c = 0; c < cols; ++c) {
                        const float inner_w =
                            std::max(16.0F, col_widths[c] - (2.0F * kTableCellPadX));
                        std::span<const text::InlineRun> cell_runs;
                        if (c < block.table_rows[r].size()) {
                            cell_runs = block.table_rows[r][c];
                        }
                        wrapped_cells.push_back(
                            wrap_inlines(measure, cell_runs, cell_size, header, inner_w));
                        row_content_h =
                            std::max(row_content_h,
                                     static_cast<float>(wrapped_cells.back().size()) * cell_line_h);
                    }
                    const float row_h = row_content_h + (2.0F * kTableCellPadY);
                    if (header) {
                        tbl.header_height = row_h;
                    }
                    tbl.row_y.push_back(row_top);
                    tbl.row_h.push_back(row_h);
                    for (std::size_t c = 0; c < cols; ++c) {
                        y = row_top + kTableCellPadY;
                        const float inner_w =
                            std::max(16.0F, col_widths[c] - (2.0F * kTableCellPadX));
                        push_wrapped(wrapped_cells[c], col_left[c] + kTableCellPadX, cell_line_h,
                                     cell_size, false, inner_w, block.alignments[c]);
                    }
                    y = row_top + row_h;
                }
                tbl.height = y - tbl.y;
                table_boxes_.push_back(std::move(tbl));
                y += kBlockGap;
                break;
            }
        }
    }

    total_height_ = std::max(y, kBodyLineHeight);
    return total_height_;
}

void MarkdownView::draw(ui::Renderer& renderer, const ui::Rect& viewport, float offset,
                        const text::MarkdownDocument& doc, const theme::Palette& palette,
                        float fade) const {
    const float view_top = offset;
    const float view_bottom = offset + viewport.height;
    const float px = 1.0F / renderer.scale();

    // 1. Table backgrounds, borders and grid lines (under text).
    for (const TableBox& tbl : table_boxes_) {
        if (tbl.y + tbl.height < view_top || tbl.y > view_bottom) {
            continue;
        }
        const ui::Rect box{viewport.x + tbl.x, viewport.y + tbl.y - offset, tbl.width, tbl.height};
        renderer.draw_box(box, {.fill = palette.surface_container_low.with_alpha(fade),
                                .radius = ui::Corners::all(6.0F),
                                .border_width = px,
                                .border = palette.outline_variant.with_alpha(0.75F * fade)});
        if (tbl.header_height > 0.0F) {
            renderer.draw_box(
                {box.x + px, box.y + px, box.width - (2.0F * px), tbl.header_height - px},
                {.fill = palette.surface_container_high.with_alpha(fade),
                 .radius = {.top_left = 5.0F,
                            .top_right = 5.0F,
                            .bottom_right = 0.0F,
                            .bottom_left = 0.0F}});
        }
        for (std::size_t r = 1; r < tbl.row_y.size(); ++r) {
            const float ry = viewport.y + tbl.row_y[r] - offset;
            if ((r % 2U) == 0U) {
                renderer.fill_rect({box.x + px, ry, box.width - (2.0F * px), tbl.row_h[r]},
                                   palette.surface_container.with_alpha(0.55F * fade));
            }
            renderer.fill_rect({box.x, ry, box.width, px},
                               palette.outline_variant.with_alpha(0.55F * fade));
        }
        for (const float cx : tbl.col_x) {
            renderer.fill_rect({viewport.x + cx, box.y, px, box.height},
                               palette.outline_variant.with_alpha(0.45F * fade));
        }
    }

    // 2. Code blocks (background, language label, highlighted lines).
    const theme::SyntaxColors& syntax_colours = palette.syntax;
    for (const CodeBox& cb : code_boxes_) {
        if (cb.y + cb.height < view_top || cb.y > view_bottom ||
            cb.block_index >= doc.blocks.size()) {
            continue;
        }
        const text::MarkdownBlock& block = doc.blocks[cb.block_index];
        const ui::Rect box{viewport.x + cb.x, viewport.y + cb.y - offset, cb.width, cb.height};
        renderer.draw_box(box, {.fill = palette.code_background.with_alpha(fade),
                                .radius = ui::Corners::all(6.0F),
                                .border_width = px,
                                .border = palette.outline_variant.with_alpha(0.5F * fade)});
        if (!block.marker.empty()) {
            const float label_w = renderer.fonts()
                                      .layout(block.marker, 11.0F, renderer.scale(), 0.0F,
                                              ui::Ellipsis::end, ui::Typeface::proportional)
                                      .width /
                                  renderer.scale();
            renderer.draw_text(block.marker, box.right() - kCodePadX - label_w, box.y + 6.0F, 11.0F,
                               palette.code_muted.with_alpha(0.85F * fade));
        }
        const float baseline_shift = (cb.line_height - (kCodeSize * 1.2F)) / 2.0F;
        const float text_room = std::max(16.0F, cb.width - (2.0F * kCodePadX));
        for (std::size_t i = 0; i < block.code_lines.size(); ++i) {
            const float line_y = cb.text_y + (static_cast<float>(i) * cb.line_height);
            if (line_y + cb.line_height < view_top || line_y > view_bottom) {
                continue;
            }
            if (block.code_lines[i].empty()) {
                continue;
            }
            const std::vector<ui::ColorRun> runs =
                i < block.code_spans.size() ? colour_runs(block.code_spans[i], syntax_colours, fade)
                                            : std::vector<ui::ColorRun>{};
            renderer.draw_text_runs(block.code_lines[i], box.x + kCodePadX,
                                    viewport.y + line_y - offset + baseline_shift, kCodeSize,
                                    palette.code_text.with_alpha(fade), runs, text_room,
                                    ui::Ellipsis::end, ui::Typeface::monospace);
        }
    }

    // 3. Horizontal rules and heading underlines.
    for (const Rule& rule : rules_) {
        if (rule.y + 2.0F < view_top || rule.y > view_bottom) {
            continue;
        }
        const float alpha = (rule.subtle ? 0.45F : 0.85F) * fade;
        renderer.fill_rect({viewport.x + rule.x, viewport.y + rule.y - offset, rule.width, px},
                           palette.outline_variant.with_alpha(alpha));
    }

    // 4. Blockquote bars.
    for (const QuoteBar& bar : quote_bars_) {
        if (bar.y + bar.height < view_top || bar.y > view_bottom) {
            continue;
        }
        renderer.draw_box(
            {viewport.x + bar.x, viewport.y + bar.y - offset, kQuoteBarWidth, bar.height},
            {.fill = palette.primary.with_alpha(0.65F * fade), .radius = ui::Corners::all(1.5F)});
    }

    // 5. List markers and task checkboxes.
    for (const ListMarker& marker : markers_) {
        if (marker.y + kBodyLineHeight < view_top || marker.y > view_bottom) {
            continue;
        }
        renderer.draw_text(marker.text, viewport.x + marker.x, viewport.y + marker.y - offset,
                           marker.size, palette.on_surface_variant.with_alpha(fade));
    }
    for (const Checkbox& cb : checkboxes_) {
        if (cb.y + kCheckboxSize < view_top || cb.y > view_bottom) {
            continue;
        }
        const ui::Rect box{viewport.x + cb.x, viewport.y + cb.y - offset, kCheckboxSize,
                           kCheckboxSize};
        if (cb.checked) {
            renderer.draw_box(
                box, {.fill = palette.primary.with_alpha(fade), .radius = ui::Corners::all(3.0F)});
            renderer.draw_box(
                {box.x + 3.0F, box.y + 3.0F, kCheckboxSize - 6.0F, kCheckboxSize - 6.0F},
                {.fill = palette.on_primary.with_alpha(fade), .radius = ui::Corners::all(1.5F)});
        } else {
            renderer.draw_box(box, {.fill = palette.surface_container_low.with_alpha(fade),
                                    .radius = ui::Corners::all(3.0F),
                                    .border_width = 1.5F,
                                    .border = palette.outline.with_alpha(fade)});
        }
    }

    // 6. Styled text lines (headings, paragraphs, lists, quotes, table cells).
    for (const TextLine& line : lines_) {
        if (line.y + line.height < view_top || line.y > view_bottom) {
            continue;
        }
        const float draw_y = viewport.y + line.y - offset + line.baseline_shift;
        const ui::Color base_color = line.muted ? palette.on_surface_variant : palette.on_surface;
        for (const PositionedRun& run : line.runs) {
            const float draw_x = viewport.x + run.x;
            if (run.style == text::InlineStyle::code) {
                const ui::Rect pill{draw_x, viewport.y + line.y - offset + 1.0F, run.width,
                                    line.height - 2.0F};
                renderer.draw_box(pill, {.fill = palette.surface_container_highest.with_alpha(fade),
                                         .radius = ui::Corners::all(4.0F)});
                renderer.draw_text(run.text, draw_x + kInlineCodePad, draw_y + 0.5F, run.size,
                                   palette.on_surface.with_alpha(fade), 0.0F, ui::Ellipsis::end,
                                   run.typeface);
            } else if (run.style == text::InlineStyle::link) {
                renderer.draw_text(run.text, draw_x, draw_y, run.size,
                                   palette.primary.with_alpha(fade), 0.0F, ui::Ellipsis::end,
                                   run.typeface);
                renderer.fill_rect({draw_x, draw_y + (run.size * 1.15F), run.width, px},
                                   palette.primary.with_alpha(0.55F * fade));
            } else {
                renderer.draw_text(run.text, draw_x, draw_y, run.size, base_color.with_alpha(fade),
                                   0.0F, ui::Ellipsis::end, run.typeface);
            }
        }
    }
}

}  // namespace nordend::views
