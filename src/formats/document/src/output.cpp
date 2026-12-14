#include "output.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace nordend::formats::document {
namespace {

// Windows-1252 bytes 0x80..0x9F mapped to Unicode code points (0 for undefined slots).
constexpr std::array<std::uint16_t, 32> kCp1252High{
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0x0000, 0x017D, 0x0000, 0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178,
};

constexpr std::array<std::uint32_t, 4> kMinUtf8Codepoint{0, 0x80U, 0x800U, 0x10000U};

bool is_valid_utf8(std::span<const std::uint8_t> bytes) noexcept {
    std::size_t i = 0;
    while (i < bytes.size()) {
        const std::uint8_t c = bytes[i];
        if (c < 0x80U) {
            ++i;
            continue;
        }
        std::size_t extra = 0;
        std::uint32_t cp = 0;
        if ((c & 0xE0U) == 0xC0U) {
            extra = 1;
            cp = c & 0x1FU;
        } else if ((c & 0xF0U) == 0xE0U) {
            extra = 2;
            cp = c & 0x0FU;
        } else if ((c & 0xF8U) == 0xF0U) {
            extra = 3;
            cp = c & 0x07U;
        } else {
            return false;
        }
        if (extra >= bytes.size() - i) {
            return false;
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            const std::uint8_t cont = bytes[i + k];
            if ((cont & 0xC0U) != 0x80U) {
                return false;
            }
            cp = (cp << 6U) | (cont & 0x3FU);
        }
        if (cp < kMinUtf8Codepoint.at(extra) || cp > 0x10FFFFU ||
            (cp >= 0xD800U && cp <= 0xDFFFU)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

std::size_t utf8_char_len(std::string_view text, std::size_t at) noexcept {
    const auto lead = static_cast<unsigned char>(text[at]);
    std::size_t len = 1;
    if ((lead & 0xE0U) == 0xC0U) {
        len = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
        len = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
        len = 4;
    }
    return std::min(len, text.size() - at);
}

std::size_t cut_utf8_bytes(std::string_view text, std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text.size();
    }
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t len = utf8_char_len(text, at);
        if (at + len > max_bytes) {
            break;
        }
        at += len;
    }
    return at;
}

bool looks_numeric(std::string_view cell) noexcept {
    if (cell.empty()) {
        return false;
    }
    std::size_t i = 0;
    if (cell[i] == '+' || cell[i] == '-') {
        ++i;
    }
    bool digits = false;
    bool dot = false;
    for (; i < cell.size(); ++i) {
        const char c = cell[i];
        if (c >= '0' && c <= '9') {
            digits = true;
        } else if ((c == '.' || c == ',') && !dot) {
            dot = true;
        } else if (c == '%' && i + 1 == cell.size()) {
            break;
        } else {
            return false;
        }
    }
    return digits;
}

}  // namespace

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU)) {
        return;
    }
    if (cp < 0x80U) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

void append_cp1252(std::string& out, std::uint8_t byte) {
    if (byte < 0x80U) {
        out.push_back(static_cast<char>(byte));
    } else if (byte < 0xA0U) {
        const std::uint16_t mapped = kCp1252High.at(byte - 0x80U);
        append_utf8(out, mapped != 0 ? std::uint32_t{mapped} : std::uint32_t{byte});
    } else {
        append_utf8(out, std::uint32_t{byte});
    }
}

bool read_prefix(int fd, std::size_t max_bytes, std::vector<std::uint8_t>& out, bool& more) {
    out.clear();
    more = false;
    const std::size_t cap =
        max_bytes < std::numeric_limits<std::size_t>::max() ? max_bytes + 1 : max_bytes;
    out.resize(cap);
    std::size_t got = 0;
    while (got < cap) {
        const ssize_t n = ::pread(fd, out.data() + got, cap - got, static_cast<off_t>(got));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            out.clear();
            return false;
        }
        if (n == 0) {
            break;
        }
        got += static_cast<std::size_t>(n);
    }
    if (got > max_bytes) {
        more = true;
        got = max_bytes;
    }
    out.resize(got);
    return true;
}

bool bytes_to_utf8(std::span<const std::uint8_t> bytes, std::string& out) {
    out.clear();
    if (bytes.size() >= 2 &&
        ((bytes[0] == 0xFFU && bytes[1] == 0xFEU) || (bytes[0] == 0xFEU && bytes[1] == 0xFFU))) {
        const bool le = bytes[0] == 0xFFU;
        out.reserve(bytes.size());
        std::size_t i = 2;
        while (i + 1 < bytes.size()) {
            const std::uint16_t unit =
                le ? static_cast<std::uint16_t>(bytes[i] |
                                                (static_cast<unsigned>(bytes[i + 1]) << 8U))
                   : static_cast<std::uint16_t>((static_cast<unsigned>(bytes[i]) << 8U) |
                                                bytes[i + 1]);
            i += 2;
            if (unit == 0) {
                return false;
            }
            if (unit >= 0xD800U && unit <= 0xDBFFU && i + 1 < bytes.size()) {
                const std::uint16_t low =
                    le ? static_cast<std::uint16_t>(bytes[i] |
                                                    (static_cast<unsigned>(bytes[i + 1]) << 8U))
                       : static_cast<std::uint16_t>((static_cast<unsigned>(bytes[i]) << 8U) |
                                                    bytes[i + 1]);
                if (low >= 0xDC00U && low <= 0xDFFFU) {
                    i += 2;
                    const std::uint32_t cp =
                        0x10000U + ((std::uint32_t{unit - 0xD800U} << 10U) | (low - 0xDC00U));
                    append_utf8(out, cp);
                    continue;
                }
            }
            if (unit >= 0xD800U && unit <= 0xDFFFU) {
                append_utf8(out, 0xFFFDU);
            } else {
                append_utf8(out, unit);
            }
        }
        return true;
    }
    if (std::ranges::find(bytes, std::uint8_t{0}) != bytes.end()) {
        return false;
    }
    if (bytes.size() >= 3 && bytes[0] == 0xEFU && bytes[1] == 0xBBU && bytes[2] == 0xBFU) {
        bytes = bytes.subspan(3);
    }
    if (is_valid_utf8(bytes)) {
        out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());  // NOLINT: bytes
        return true;
    }
    out.reserve(bytes.size() + (bytes.size() / 4));
    for (const std::uint8_t b : bytes) {
        append_cp1252(out, b);
    }
    return true;
}

std::string sanitize_inline(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80U) {
            if (c < 0x20U || c == 0x7FU) {
                out.push_back(' ');
            } else {
                out.push_back(static_cast<char>(c));
            }
            ++i;
            continue;
        }
        std::size_t extra = 0;
        std::uint32_t cp = 0;
        if ((c & 0xE0U) == 0xC0U) {
            extra = 1;
            cp = c & 0x1FU;
        } else if ((c & 0xF0U) == 0xE0U) {
            extra = 2;
            cp = c & 0x0FU;
        } else if ((c & 0xF8U) == 0xF0U) {
            extra = 3;
            cp = c & 0x07U;
        } else {
            ++i;
            continue;
        }
        bool ok = extra < text.size() - i;
        for (std::size_t k = 1; ok && k <= extra; ++k) {
            const auto cont = static_cast<unsigned char>(text[i + k]);
            if ((cont & 0xC0U) != 0x80U) {
                ok = false;
            } else {
                cp = (cp << 6U) | (cont & 0x3FU);
            }
        }
        if (ok && cp >= kMinUtf8Codepoint.at(extra) && cp <= 0x10FFFFU &&
            (cp < 0xD800U || cp > 0xDFFFU)) {
            if (cp == 0x00A0U) {
                out.push_back(' ');  // NBSP -> plain space for alignment
            } else {
                out.append(text.substr(i, extra + 1));
            }
            i += extra + 1;
        } else {
            ++i;
        }
    }
    return out;
}

std::size_t utf8_columns(std::string_view text) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size();) {
        i += utf8_char_len(text, i);
        ++count;
    }
    return count;
}

std::string fit_columns(std::string_view text, std::size_t max_cols) {
    if (max_cols == 0) {
        return {};
    }
    if (utf8_columns(text) <= max_cols) {
        return std::string{text};
    }
    const std::size_t keep = max_cols > 1 ? max_cols - 1 : 0;
    std::size_t pos = 0;
    std::size_t cols = 0;
    while (pos < text.size() && cols < keep) {
        pos += utf8_char_len(text, pos);
        ++cols;
    }
    std::string out{text.substr(0, pos)};
    out += "\xE2\x80\xA6";  // …
    return out;
}

TextBuilder::TextBuilder(const nordend::text::Limits& limits, std::string language)
    : limits_{limits},
      line_limit_{limits.max_lines == 0 ? limits.max_bytes
                                        : std::min(limits.max_lines, limits.max_bytes)} {
    text_.extracted = true;
    text_.encoding = nordend::text::Encoding::utf8;
    text_.language = std::move(language);
}

bool TextBuilder::add_line(std::string line, const std::vector<nordend::text::Span>& spans) {
    if (full_) {
        return false;
    }
    if (text_.lines.size() >= line_limit_ || limits_.max_line_bytes == 0) {
        full_ = true;
        text_.truncated = true;
        return false;
    }
    const std::size_t cut = cut_utf8_bytes(line, limits_.max_line_bytes);
    if (cut < line.size()) {
        line.resize(cut);
    }
    const std::size_t sep = text_.lines.empty() ? 0 : 1;
    const std::size_t room =
        total_bytes_ < limits_.max_bytes ? limits_.max_bytes - total_bytes_ : 0;
    if (line.size() + sep > room) {
        if (text_.lines.empty() && limits_.max_bytes > 0) {
            line.resize(cut_utf8_bytes(line, limits_.max_bytes));
            full_ = true;
            text_.truncated = true;
        } else {
            full_ = true;
            text_.truncated = true;
            return false;
        }
    }
    // Keep only valid, non-overlapping spans inside the (possibly truncated) line.
    std::vector<nordend::text::Span> clean;
    clean.reserve(spans.size());
    std::uint32_t prev_end = 0;
    const auto line_len = static_cast<std::uint32_t>(line.size());
    for (nordend::text::Span span : spans) {
        if (span.start >= line_len || span.length == 0 || span.start < prev_end) {
            continue;
        }
        span.length = std::min(span.length, line_len - span.start);
        if (span.length == 0) {
            continue;
        }
        prev_end = span.start + span.length;
        clean.push_back(span);
    }
    total_bytes_ += sep + line.size();
    text_.lines.push_back(std::move(line));
    text_.spans.push_back(std::move(clean));
    return !full_;
}

bool TextBuilder::has_heading_at(std::size_t line) const noexcept {
    return !text_.headings.empty() && text_.headings.back().line == line;
}

bool TextBuilder::add_blank() {
    if (text_.lines.empty() ||
        (text_.lines.back().empty() && !has_heading_at(text_.lines.size() - 1))) {
        return !full_;
    }
    return add_line({});
}

bool TextBuilder::add_heading(std::string_view title) {
    const std::string clean = sanitize_inline(title);
    const std::size_t first = clean.find_first_not_of(' ');
    if (first == std::string::npos) {
        return !full_;
    }
    const std::size_t last = clean.find_last_not_of(' ');
    std::string trimmed = clean.substr(first, last - first + 1);
    if (!add_blank()) {
        return false;
    }
    const auto len = static_cast<std::uint32_t>(trimmed.size());
    return add_line(std::move(trimmed),
                    {{.start = 0, .length = len, .style = nordend::text::Style::function}});
}

bool TextBuilder::add_placeholder_heading(nordend::text::HeadingKind kind, std::uint32_t number) {
    if (full_) {
        return false;
    }
    if (number == 0 || number > nordend::text::kMaxHeadingNumber) {
        text_.truncated = true;
        return false;
    }
    if (text_.headings.size() >= nordend::text::kMaxPlaceholderHeadings) {
        full_ = true;
        text_.truncated = true;
        return false;
    }
    if (!add_blank()) {
        return false;
    }
    const std::size_t line_index = text_.lines.size();
    const bool ok = add_line({});
    if (text_.lines.size() > line_index) {
        text_.headings.push_back(
            {.line = static_cast<std::uint32_t>(line_index), .kind = kind, .number = number});
    }
    return ok;
}

bool TextBuilder::add_paragraph(std::string_view paragraph) {
    const std::string clean = sanitize_inline(paragraph);
    std::size_t pos = clean.find_first_not_of(' ');
    if (pos == std::string::npos) {
        return !full_;
    }
    const std::size_t end_all = clean.find_last_not_of(' ') + 1;
    const std::size_t max_bytes = limits_.max_line_bytes;
    if (max_bytes == 0) {
        full_ = true;
        text_.truncated = true;
        return false;
    }
    while (pos < end_all && !full_) {
        while (pos < end_all && clean[pos] == ' ') {
            ++pos;
        }
        if (pos >= end_all) {
            break;
        }
        std::size_t cur = pos;
        std::size_t cols = 0;
        std::size_t last_space = std::string::npos;
        while (cur < end_all && cols < kWrapColumns) {
            const std::size_t step = utf8_char_len(clean, cur);
            if ((cur - pos) + step > max_bytes) {
                break;
            }
            if (clean[cur] == ' ') {
                last_space = cur;
            }
            cur += step;
            ++cols;
        }
        if (cur == pos) {
            // Single UTF-8 character wider than max_bytes (tiny test limit): skip it safely.
            pos += utf8_char_len(clean, pos);
            continue;
        }
        std::size_t cut = cur;
        if (cur < end_all && clean[cur] != ' ' && last_space != std::string::npos &&
            last_space > pos) {
            cut = last_space;
        }
        std::size_t trim = cut;
        while (trim > pos && clean[trim - 1] == ' ') {
            --trim;
        }
        if (!add_line(clean.substr(pos, trim - pos))) {
            return false;
        }
        pos = cut;
    }
    return !full_;
}

bool TextBuilder::add_table(const std::vector<std::vector<std::string>>& rows, bool header_rule) {
    if (rows.empty()) {
        return !full_;
    }
    std::size_t col_count = 0;
    for (const auto& row : rows) {
        col_count = std::max(col_count, std::min(row.size(), kMaxTableCols));
    }
    if (col_count == 0) {
        return !full_;
    }
    // Sanitize and clamp cells to kMaxColWidth, then compute each column's display width.
    std::vector<std::size_t> widths(col_count, 1);
    std::vector<std::vector<std::string>> cells;
    cells.reserve(rows.size());
    for (const auto& row : rows) {
        std::vector<std::string> out_row;
        const std::size_t cols = std::min(row.size(), col_count);
        out_row.reserve(cols);
        for (std::size_t c = 0; c < cols; ++c) {
            std::string cell = sanitize_inline(row[c]);
            const std::size_t first = cell.find_first_not_of(' ');
            if (first == std::string::npos) {
                cell.clear();
            } else {
                const std::size_t last = cell.find_last_not_of(' ');
                cell = fit_columns(std::string_view{cell}.substr(first, last - first + 1),
                                   kMaxColWidth);
            }
            widths[c] = std::max(widths[c], utf8_columns(cell));
            out_row.push_back(std::move(cell));
        }
        cells.push_back(std::move(out_row));
    }
    const bool ascii_box = limits_.max_line_bytes < 16;
    const std::string_view vbar = ascii_box ? " | " : " \xE2\x94\x82 ";
    const std::string_view hdash = ascii_box ? "-" : "\xE2\x94\x80";
    const std::string_view cross = ascii_box ? "-+-" : "\xE2\x94\x80\xE2\x94\xBC\xE2\x94\x80";

    for (std::size_t r = 0; r < cells.size(); ++r) {
        std::string line;
        std::vector<nordend::text::Span> spans;
        spans.reserve(col_count * 2);
        for (std::size_t c = 0; c < col_count; ++c) {
            if (c > 0) {
                const auto sep_start = static_cast<std::uint32_t>(line.size());
                line += vbar;
                spans.push_back({.start = sep_start,
                                 .length = static_cast<std::uint32_t>(vbar.size()),
                                 .style = nordend::text::Style::comment});
            }
            const std::string_view cell =
                c < cells[r].size() ? std::string_view{cells[r][c]} : std::string_view{};
            const std::size_t cell_cols = utf8_columns(cell);
            const std::size_t pad = widths[c] > cell_cols ? widths[c] - cell_cols : 0;
            const bool numeric = r > 0 && looks_numeric(cell);
            if (numeric && pad > 0) {
                line.append(pad, ' ');
            }
            if (!cell.empty()) {
                const auto cell_start = static_cast<std::uint32_t>(line.size());
                line += cell;
                if (r == 0 && header_rule) {
                    spans.push_back({.start = cell_start,
                                     .length = static_cast<std::uint32_t>(cell.size()),
                                     .style = nordend::text::Style::function});
                } else if (numeric) {
                    spans.push_back({.start = cell_start,
                                     .length = static_cast<std::uint32_t>(cell.size()),
                                     .style = nordend::text::Style::number});
                }
            }
            if (!numeric && c + 1 < col_count && pad > 0) {
                line.append(pad, ' ');
            }
        }
        if (!add_line(std::move(line), spans)) {
            return false;
        }
        if (r == 0 && header_rule && cells.size() > 1) {
            std::string rule;
            for (std::size_t c = 0; c < col_count; ++c) {
                if (c > 0) {
                    rule += cross;
                }
                const std::size_t w = std::max<std::size_t>(widths[c], 1);
                for (std::size_t k = 0; k < w; ++k) {
                    rule += hdash;
                }
            }
            const auto rule_len = static_cast<std::uint32_t>(rule.size());
            if (!add_line(
                    std::move(rule),
                    {{.start = 0, .length = rule_len, .style = nordend::text::Style::comment}})) {
                return false;
            }
        }
    }
    return !full_;
}

nordend::text::Text TextBuilder::finish() {
    // Drop trailing blank lines (keeping empty lines that hold placeholder headings).
    while (!text_.lines.empty() && text_.lines.back().empty() &&
           !has_heading_at(text_.lines.size() - 1)) {
        text_.lines.pop_back();
        if (!text_.spans.empty()) {
            text_.spans.pop_back();
        }
    }
    return std::move(text_);
}

}  // namespace nordend::formats::document
