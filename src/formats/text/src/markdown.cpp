#include "nordend/formats/text/markdown.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "languages.hpp"
#include "nordend/formats/text/syntax.hpp"

namespace nordend::formats::text {
namespace {

using nordend::text::BlockKind;
using nordend::text::InlineRun;
using nordend::text::InlineStyle;
using nordend::text::MarkdownBlock;
using nordend::text::MarkdownDocument;
using nordend::text::TableAlign;
using nordend::text::TaskState;

constexpr std::size_t kMaxInlineDepth = 4;
constexpr std::size_t kMaxFrontMatterLines = 64;
constexpr std::size_t kMaxCodeRunLength = 16;
constexpr std::size_t kMaxLinkDestBytes = 2048;
constexpr std::size_t kJoinedSlackBytes = 4096;

bool is_space(char c) noexcept { return c == ' ' || c == '\t'; }

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

bool is_ascii_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool is_word(char c) noexcept {
    return is_ascii_alpha(c) || is_digit(c) || static_cast<unsigned char>(c) >= 0x80U;
}

bool is_ascii_punct(char c) noexcept {
    return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') || (c >= '[' && c <= '`') ||
           (c >= '{' && c <= '~');
}

bool is_utf8_continuation(char c) noexcept {
    return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
}

std::string_view trim_start(std::string_view text) noexcept {
    while (!text.empty() && is_space(text.front())) {
        text.remove_prefix(1);
    }
    return text;
}

std::string_view trim_end(std::string_view text) noexcept {
    while (!text.empty() && is_space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view trim(std::string_view text) noexcept { return trim_end(trim_start(text)); }

std::size_t leading_spaces(std::string_view line) noexcept {
    std::size_t count = 0;
    while (count < line.size() && line[count] == ' ') {
        ++count;
    }
    return count;
}

bool is_blank(std::string_view line) noexcept { return trim_start(line).empty(); }

// Cuts text to at most max_bytes without splitting a UTF-8 sequence.
std::string_view cut_utf8(std::string_view text, std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    while (end > 0 && is_utf8_continuation(text[end])) {
        --end;
    }
    return text.substr(0, end);
}

// Replaces control characters with spaces (never leaves '\0', '\r' or '\n').
std::string sanitize_piece(std::string_view piece) {
    std::string out;
    out.reserve(piece.size());
    for (const char ch : piece) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20U || byte == 0x7FU) {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

InlineStyle combine_emphasis(InlineStyle base, std::size_t stars) noexcept {
    if (base == InlineStyle::link) {
        return InlineStyle::link;
    }
    bool bold = base == InlineStyle::bold || base == InlineStyle::bold_italic;
    bool italic = base == InlineStyle::italic || base == InlineStyle::bold_italic;
    if (stars == 1) {
        italic = true;
    } else if (stars == 2) {
        bold = true;
    } else {
        bold = true;
        italic = true;
    }
    if (bold && italic) {
        return InlineStyle::bold_italic;
    }
    if (bold) {
        return InlineStyle::bold;
    }
    return InlineStyle::italic;
}

struct ParseLimits {
    std::size_t budget{nordend::text::kMaxMarkdownTextBytes};
    std::size_t total_runs{0};
    std::size_t total_table_cells{0};
    bool truncated{false};
};

void append_joined(std::string& joined, std::string_view part, std::size_t cap, bool& truncated) {
    if (part.empty()) {
        return;
    }
    if (joined.size() >= cap) {
        truncated = true;
        return;
    }
    if (!joined.empty()) {
        if (joined.size() + 1 >= cap) {
            truncated = true;
            return;
        }
        joined.push_back(' ');
    }
    const std::size_t room = cap - joined.size();
    const std::string_view take = cut_utf8(part, room);
    if (take.size() < part.size()) {
        truncated = true;
    }
    joined.append(take);
}

void append_run(std::vector<InlineRun>& out, InlineStyle style, std::string_view text,
                ParseLimits& state) {
    if (text.empty()) {
        return;
    }
    if (state.budget == 0) {
        state.truncated = true;
        return;
    }
    std::string_view piece = text;
    if (piece.size() > state.budget) {
        piece = cut_utf8(piece, state.budget);
        state.truncated = true;
    }
    if (piece.empty()) {
        state.budget = 0;
        state.truncated = true;
        return;
    }
    std::string clean = sanitize_piece(piece);
    if (!out.empty() && out.back().style == style) {
        out.back().text.append(clean);
        state.budget -= clean.size();
        return;
    }
    if (out.size() >= nordend::text::kMaxMarkdownRunsPerBlock ||
        state.total_runs >= nordend::text::kMaxMarkdownTotalRuns) {
        state.truncated = true;
        return;
    }
    state.budget -= clean.size();
    ++state.total_runs;
    out.push_back({.text = std::move(clean), .style = style});
}

// Skips a backtick code span at `i` (at '`'); records unclosed lengths in `no_code` so repeated
// unclosed backticks never cause quadratic rescanning. Returns the index past the span (or past
// the opening run if unclosed).
std::size_t skip_code_span(std::string_view input, std::size_t i,
                           std::array<std::size_t, kMaxCodeRunLength + 1>& no_code) noexcept {
    std::size_t run = i;
    while (run < input.size() && input[run] == '`') {
        ++run;
    }
    const std::size_t len = run - i;
    if (len > kMaxCodeRunLength || run >= no_code.at(len)) {
        return run;
    }
    std::size_t scan = run;
    while (scan < input.size()) {
        if (input[scan] != '`') {
            ++scan;
            continue;
        }
        std::size_t end = scan;
        while (end < input.size() && input[end] == '`') {
            ++end;
        }
        if (end - scan == len) {
            return end;
        }
        scan = end;
    }
    no_code.at(len) = run;
    return run;
}

// Finds a matching closing bracket ']' starting from open_pos (at '['), skipping escaped characters
// and inline code spans. Allows one nested image `![...]` (e.g. linked badges), and stops on bare
// '[' so sequences like "[[[[[...[a](b)" stay O(n). Returns npos if none is found.
std::size_t find_closing_bracket(std::string_view input, std::size_t open_pos) noexcept {
    std::array<std::size_t, kMaxCodeRunLength + 1> no_code{};
    no_code.fill(std::string_view::npos);
    std::size_t depth = 1;
    std::size_t i = open_pos + 1;
    while (i < input.size()) {
        const char ch = input[i];
        if (ch == '\\' && i + 1 < input.size()) {
            i += 2;
            continue;
        }
        if (ch == '`') {
            i = skip_code_span(input, i, no_code);
            continue;
        }
        if (ch == '!' && i + 1 < input.size() && input[i + 1] == '[' && depth < 2) {
            ++depth;
            i += 2;
            continue;
        }
        if (ch == '[') {
            return std::string_view::npos;
        }
        if (ch == ']') {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
        ++i;
    }
    return std::string_view::npos;
}

// Finds the closing ')' of a link destination starting from open_pos (at '('), allowing balanced
// parentheses (e.g. Wikipedia URLs), bounded to kMaxLinkDestBytes so pathological input stays O(n).
std::size_t find_closing_paren(std::string_view input, std::size_t open_pos) noexcept {
    std::size_t depth = 1;
    std::size_t i = open_pos + 1;
    const std::size_t limit = std::min(input.size(), open_pos + 1 + kMaxLinkDestBytes);
    while (i < limit) {
        const char ch = input[i];
        if (ch == '\\' && i + 1 < limit) {
            i += 2;
            continue;
        }
        if (ch == '(') {
            if (depth < 8) {
                ++depth;
            }
        } else if (ch == ')') {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
        ++i;
    }
    return std::string_view::npos;
}

// Finds a closing run of exactly `len` emphasis characters `delim` starting at `from`, skipping
// escapes and code spans. Returns the start index of the closing run, or npos.
std::size_t find_emphasis_close(std::string_view input, std::size_t from, char delim,
                                std::size_t len) noexcept {
    std::array<std::size_t, kMaxCodeRunLength + 1> no_code{};
    no_code.fill(std::string_view::npos);
    std::size_t i = from;
    while (i < input.size()) {
        const char ch = input[i];
        if (ch == '\\' && i + 1 < input.size()) {
            i += 2;
            continue;
        }
        if (ch == '`') {
            i = skip_code_span(input, i, no_code);
            continue;
        }
        if (ch == delim) {
            std::size_t end = i;
            while (end < input.size() && input[end] == delim) {
                ++end;
            }
            const bool right_flanking =
                i > from && !is_space(input[i - 1]) &&
                (delim != '_' || end >= input.size() || !is_word(input[end]));
            if (end - i == len && right_flanking) {
                return i;
            }
            i = end;
            continue;
        }
        ++i;
    }
    return std::string_view::npos;
}

// Strips inline markup from an image alt text to produce plain display text.
std::string plain_alt_text(std::string_view alt) {
    std::string out;
    out.reserve(alt.size());
    for (std::size_t i = 0; i < alt.size(); ++i) {
        if (alt[i] == '\\' && i + 1 < alt.size() && is_ascii_punct(alt[i + 1])) {
            out.push_back(alt[++i]);
        } else if (alt[i] != '`' && alt[i] != '*') {
            out.push_back(alt[i]);
        }
    }
    return std::string{trim(out)};
}

// Linear-time inline parser (bounded depth, failure-position memoization per opener kind).
// NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxInlineDepth (4) on strictly shorter slices
void parse_inline_impl(std::string_view input, InlineStyle base_style, std::size_t depth,
                       std::vector<InlineRun>& out, ParseLimits& state) {
    std::array<std::size_t, kMaxCodeRunLength + 1> no_code{};
    no_code.fill(std::string_view::npos);
    std::array<std::size_t, 6> no_emph{};
    no_emph.fill(std::string_view::npos);
    const std::size_t last_bracket = input.rfind(']');
    const std::size_t last_paren = input.rfind(')');
    const std::size_t last_gt = input.rfind('>');

    std::size_t pos = 0;
    std::size_t plain_start = 0;
    const auto flush_plain = [&](std::size_t up_to) {
        if (up_to > plain_start) {
            append_run(out, base_style, input.substr(plain_start, up_to - plain_start), state);
        }
    };

    while (pos < input.size() && state.budget > 0) {
        const char ch = input[pos];
        if (ch == '\\' && pos + 1 < input.size() && is_ascii_punct(input[pos + 1])) {
            flush_plain(pos);
            append_run(out, base_style, input.substr(pos + 1, 1), state);
            pos += 2;
            plain_start = pos;
            continue;
        }
        if (ch == '`') {
            std::size_t end = pos;
            while (end < input.size() && input[end] == '`') {
                ++end;
            }
            const std::size_t len = end - pos;
            if (len <= kMaxCodeRunLength && end < no_code.at(len)) {
                std::size_t scan = end;
                std::size_t close = std::string_view::npos;
                while (scan < input.size()) {
                    if (input[scan] != '`') {
                        ++scan;
                        continue;
                    }
                    std::size_t run_end = scan;
                    while (run_end < input.size() && input[run_end] == '`') {
                        ++run_end;
                    }
                    if (run_end - scan == len) {
                        close = scan;
                        break;
                    }
                    scan = run_end;
                }
                if (close != std::string_view::npos) {
                    flush_plain(pos);
                    std::string_view code = input.substr(end, close - end);
                    if (code.size() >= 2 && code.front() == ' ' && code.back() == ' ' &&
                        code.find_first_not_of(' ') != std::string_view::npos) {
                        code.remove_prefix(1);
                        code.remove_suffix(1);
                    }
                    append_run(out, InlineStyle::code, code, state);
                    pos = close + len;
                    plain_start = pos;
                    continue;
                }
                no_code.at(len) = end;
            }
            pos = end;
            continue;
        }
        // Image: ![alt](url) -> alt text only (never fetched over network or read from disk).
        if (ch == '!' && pos + 1 < input.size() && input[pos + 1] == '[' &&
            last_bracket != std::string_view::npos && pos + 1 < last_bracket) {
            const std::size_t close_br = find_closing_bracket(input, pos + 1);
            if (close_br != std::string_view::npos && close_br + 1 < input.size() &&
                input[close_br + 1] == '(' && last_paren != std::string_view::npos &&
                close_br + 1 < last_paren) {
                const std::size_t close_par = find_closing_paren(input, close_br + 1);
                if (close_par != std::string_view::npos) {
                    flush_plain(pos);
                    const std::string alt =
                        plain_alt_text(input.substr(pos + 2, close_br - (pos + 2)));
                    const std::string label = alt.empty() ? "[image]" : ("[" + alt + "]");
                    append_run(out, combine_emphasis(base_style, 1), label, state);
                    pos = close_par + 1;
                    plain_start = pos;
                    continue;
                }
            }
            ++pos;
            continue;
        }
        // Link: [text](url) or reference link [text][ref] -> label shown as link text, never
        // opened.
        if (ch == '[' && last_bracket != std::string_view::npos && pos < last_bracket) {
            const std::size_t close_br = find_closing_bracket(input, pos);
            if (close_br == std::string_view::npos) {
                ++pos;
                continue;
            }
            if (close_br + 1 < input.size() && input[close_br + 1] == '(' &&
                last_paren != std::string_view::npos && close_br + 1 < last_paren) {
                const std::size_t close_par = find_closing_paren(input, close_br + 1);
                if (close_par != std::string_view::npos) {
                    flush_plain(pos);
                    const std::string_view label = input.substr(pos + 1, close_br - (pos + 1));
                    if (!label.empty()) {
                        if (depth < kMaxInlineDepth) {
                            parse_inline_impl(label, InlineStyle::link, depth + 1, out, state);
                        } else {
                            append_run(out, InlineStyle::link, label, state);
                        }
                    }
                    pos = close_par + 1;
                    plain_start = pos;
                    continue;
                }
            }
            if (close_br + 1 < input.size() && input[close_br + 1] == '[' &&
                close_br + 1 < last_bracket) {
                const std::size_t close_ref = find_closing_bracket(input, close_br + 1);
                if (close_ref != std::string_view::npos) {
                    flush_plain(pos);
                    const std::string_view label = input.substr(pos + 1, close_br - (pos + 1));
                    if (!label.empty()) {
                        if (depth < kMaxInlineDepth) {
                            parse_inline_impl(label, InlineStyle::link, depth + 1, out, state);
                        } else {
                            append_run(out, InlineStyle::link, label, state);
                        }
                    }
                    pos = close_ref + 1;
                    plain_start = pos;
                    continue;
                }
            }
            ++pos;
            continue;
        }
        // Autolink: <https://...>, <http://...>, <mailto:...> (stops on space or '<' in O(n)).
        if (ch == '<' && last_gt != std::string_view::npos && pos + 1 < last_gt) {
            const std::string_view rest = input.substr(pos + 1);
            if (rest.starts_with("https://") || rest.starts_with("http://") ||
                rest.starts_with("mailto:")) {
                const std::size_t limit = std::min(last_gt + 1, pos + 1 + kMaxLinkDestBytes);
                std::size_t scan = pos + 1;
                while (scan < limit && input[scan] != '>' && input[scan] != '<' &&
                       !is_space(input[scan])) {
                    ++scan;
                }
                if (scan < limit && input[scan] == '>') {
                    flush_plain(pos);
                    append_run(out, InlineStyle::link, input.substr(pos + 1, scan - (pos + 1)),
                               state);
                    pos = scan + 1;
                    plain_start = pos;
                    continue;
                }
            }
            ++pos;
            continue;
        }
        // Emphasis: *, **, ***, _, __, ___
        if ((ch == '*' || ch == '_') && depth < kMaxInlineDepth) {
            std::size_t end = pos;
            while (end < input.size() && input[end] == ch) {
                ++end;
            }
            const std::size_t len = end - pos;
            const bool opens = len <= 3 && end < input.size() && !is_space(input[end]) &&
                               (ch != '_' || pos == 0 || !is_word(input[pos - 1]));
            if (opens) {
                const std::size_t slot = (ch == '_' ? std::size_t{3} : std::size_t{0}) + (len - 1);
                if (end < no_emph.at(slot)) {
                    const std::size_t close = find_emphasis_close(input, end, ch, len);
                    if (close != std::string_view::npos) {
                        flush_plain(pos);
                        parse_inline_impl(input.substr(end, close - end),
                                          combine_emphasis(base_style, len), depth + 1, out, state);
                        pos = close + len;
                        plain_start = pos;
                        continue;
                    }
                    no_emph.at(slot) = end;
                }
            }
            pos = end;
            continue;
        }
        ++pos;
    }
    if (state.budget > 0) {
        flush_plain(input.size());
    }
}

std::vector<InlineRun> parse_inline(std::string_view input, ParseLimits& state) {
    std::vector<InlineRun> out;
    parse_inline_impl(input, InlineStyle::plain, 0, out, state);
    return out;
}

// -----------------------------------------------------------------------------------------------
// Block recognizers

struct FenceInfo {
    char ch{'\0'};
    std::size_t length{0};
    std::string language;
};

bool parse_fence_open(std::string_view line, FenceInfo& out) {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size()) {
        return false;
    }
    const char ch = line[indent];
    if (ch != '`' && ch != '~') {
        return false;
    }
    std::size_t end = indent;
    while (end < line.size() && line[end] == ch) {
        ++end;
    }
    const std::size_t length = end - indent;
    const std::string_view info = line.substr(end);
    if (length < 3 || (ch == '`' && info.find('`') != std::string_view::npos)) {
        return false;
    }
    std::size_t word = 0;
    while (word < info.size() && (is_space(info[word]) || info[word] == '{' || info[word] == '.')) {
        ++word;
    }
    std::size_t word_end = word;
    while (word_end < info.size() && !is_space(info[word_end]) && info[word_end] != '}' &&
           info[word_end] != ',') {
        ++word_end;
    }
    out.ch = ch;
    out.length = length;
    out.language = std::string{info.substr(word, std::min<std::size_t>(word_end - word, 32))};
    return true;
}

bool is_fence_close(std::string_view line, char ch, std::size_t length) noexcept {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size()) {
        return false;
    }
    const std::string_view rest = trim_end(line.substr(indent));
    return rest.size() >= length && rest.find_first_not_of(ch) == std::string_view::npos;
}

bool is_horizontal_rule(std::string_view line) noexcept {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size()) {
        return false;
    }
    const std::string_view rest = trim_end(line.substr(indent));
    const char ch = rest.front();
    if (ch != '-' && ch != '*' && ch != '_') {
        return false;
    }
    std::size_t count = 0;
    for (const char c : rest) {
        if (c == ch) {
            ++count;
        } else if (!is_space(c)) {
            return false;
        }
    }
    return count >= 3;
}

bool parse_atx_heading(std::string_view line, std::uint8_t& level,
                       std::string_view& text) noexcept {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size() || line[indent] != '#') {
        return false;
    }
    std::size_t hashes = 0;
    while (indent + hashes < line.size() && line[indent + hashes] == '#') {
        ++hashes;
    }
    if (hashes == 0 || hashes > 6) {
        return false;
    }
    const std::size_t after = indent + hashes;
    if (after < line.size() && !is_space(line[after])) {
        return false;
    }
    std::string_view content = trim(line.substr(after));
    // Optional closing hashes preceded by a space (or occupying the whole heading).
    std::size_t end = content.size();
    while (end > 0 && content[end - 1] == '#') {
        --end;
    }
    if (end < content.size() && (end == 0 || is_space(content[end - 1]))) {
        content = trim_end(content.substr(0, end));
    }
    level = static_cast<std::uint8_t>(hashes);
    text = content;
    return true;
}

// 1 for ===, 2 for ---, 0 otherwise.
std::uint8_t setext_level(std::string_view line) noexcept {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size()) {
        return 0;
    }
    const std::string_view rest = trim_end(line.substr(indent));
    const char ch = rest.front();
    if (ch == '=' && rest.find_first_not_of('=') == std::string_view::npos) {
        return 1;
    }
    if (ch == '-' && rest.size() >= 2 && rest.find_first_not_of('-') == std::string_view::npos) {
        return 2;
    }
    return 0;
}

bool parse_blockquote_line(std::string_view line, std::uint8_t& depth,
                           std::string_view& content) noexcept {
    std::size_t pos = leading_spaces(line);
    if (pos > 3 || pos >= line.size() || line[pos] != '>') {
        return false;
    }
    std::size_t count = 0;
    while (pos < line.size() && line[pos] == '>') {
        ++count;
        ++pos;
        if (pos < line.size() && line[pos] == ' ') {
            ++pos;
        }
        std::size_t extra = 0;
        while (pos + extra < line.size() && extra < 3 && line[pos + extra] == ' ') {
            ++extra;
        }
        if (pos + extra < line.size() && line[pos + extra] == '>') {
            pos += extra;
        }
    }
    depth = static_cast<std::uint8_t>(
        std::clamp<std::size_t>(count, 1, nordend::text::kMaxMarkdownNesting));
    content = line.substr(pos);
    return true;
}

struct ListStart {
    std::uint8_t level{0};
    std::string marker;
    TaskState task{TaskState::none};
    std::string_view content;
};

bool parse_list_start(std::string_view line, ListStart& out) {
    const std::size_t indent = leading_spaces(line);
    if (indent >= line.size()) {
        return false;
    }
    std::size_t pos = indent;
    std::string marker;
    if (line[pos] == '-' || line[pos] == '*' || line[pos] == '+') {
        if (indent <= 3 && is_horizontal_rule(line)) {
            return false;
        }
        ++pos;
        marker = "•";
    } else {
        const std::size_t digits_start = pos;
        while (pos < line.size() && pos - digits_start < 9 && is_digit(line[pos])) {
            ++pos;
        }
        if (pos == digits_start || pos >= line.size() || (line[pos] != '.' && line[pos] != ')')) {
            return false;
        }
        marker = std::string{line.substr(digits_start, pos - digits_start)} + ".";
        ++pos;
    }
    if (pos < line.size() && !is_space(line[pos])) {
        return false;
    }
    while (pos < line.size() && is_space(line[pos])) {
        ++pos;
    }
    TaskState task = TaskState::none;
    const std::string_view rest = line.substr(pos);
    if (rest.size() >= 3 && rest[0] == '[' && rest[2] == ']' &&
        (rest[1] == ' ' || rest[1] == 'x' || rest[1] == 'X') &&
        (rest.size() == 3 || is_space(rest[3]))) {
        task = rest[1] == ' ' ? TaskState::unchecked : TaskState::checked;
        pos += 3;
        while (pos < line.size() && is_space(line[pos])) {
            ++pos;
        }
    }
    const std::size_t level =
        std::min<std::size_t>(indent / 2, nordend::text::kMaxMarkdownNesting - 1);
    out.level = static_cast<std::uint8_t>(level);
    out.marker = std::move(marker);
    out.task = task;
    out.content = line.substr(pos);
    return true;
}

// [label]: url (skipped in rendered view so link references do not clutter the page).
bool is_link_definition(std::string_view line) noexcept {
    const std::size_t indent = leading_spaces(line);
    if (indent > 3 || indent >= line.size() || line[indent] != '[') {
        return false;
    }
    const std::size_t close = line.find("]:", indent);
    if (close == std::string_view::npos || close <= indent + 1) {
        return false;
    }
    return !trim(line.substr(close + 2)).empty();
}

// Splits a GFM table row into cell strings, respecting \| escapes and inline code `...`.
std::vector<std::string> split_table_row(std::string_view line) {
    std::string_view trimmed = trim(line);
    if (!trimmed.empty() && trimmed.front() == '|') {
        trimmed.remove_prefix(1);
    }
    if (!trimmed.empty() && trimmed.back() == '|') {
        // Keep trailing pipe if escaped (\|).
        std::size_t backslashes = 0;
        std::size_t k = trimmed.size() - 1;
        while (k > 0 && trimmed[k - 1] == '\\') {
            ++backslashes;
            --k;
        }
        if ((backslashes % 2U) == 0U) {
            trimmed.remove_suffix(1);
        }
    }
    std::vector<std::string> cells;
    std::string current;
    std::array<std::size_t, kMaxCodeRunLength + 1> no_code{};
    no_code.fill(std::string_view::npos);
    std::size_t i = 0;
    while (i < trimmed.size()) {
        const char ch = trimmed[i];
        if (ch == '\\' && i + 1 < trimmed.size() && trimmed[i + 1] == '|') {
            current.push_back('|');
            i += 2;
            continue;
        }
        if (ch == '`') {
            const std::size_t after = skip_code_span(trimmed, i, no_code);
            current.append(trimmed.substr(i, after - i));
            i = after;
            continue;
        }
        if (ch == '|') {
            cells.emplace_back(trim(current));
            current.clear();
            if (cells.size() >= nordend::text::kMaxMarkdownTableCols) {
                return cells;
            }
            ++i;
            continue;
        }
        current.push_back(ch);
        ++i;
    }
    cells.emplace_back(trim(current));
    return cells;
}

bool parse_table_separator(std::string_view line, std::vector<TableAlign>& alignments) {
    if (line.find('|') == std::string_view::npos) {
        return false;
    }
    const std::vector<std::string> cells = split_table_row(line);
    if (cells.empty() || cells.size() > nordend::text::kMaxMarkdownTableCols) {
        return false;
    }
    alignments.clear();
    alignments.reserve(cells.size());
    for (const std::string& cell : cells) {
        if (cell.empty()) {
            return false;
        }
        std::string_view view = cell;
        const bool left_colon = view.front() == ':';
        if (left_colon) {
            view.remove_prefix(1);
        }
        const bool right_colon = !view.empty() && view.back() == ':';
        if (right_colon) {
            view.remove_suffix(1);
        }
        if (view.empty() || view.find_first_not_of('-') != std::string_view::npos) {
            return false;
        }
        if (left_colon && right_colon) {
            alignments.push_back(TableAlign::center);
        } else if (right_colon) {
            alignments.push_back(TableAlign::right);
        } else {
            alignments.push_back(TableAlign::left);
        }
    }
    return true;
}

bool starts_table(std::span<const std::string> lines, std::size_t index,
                  std::vector<TableAlign>& alignments) {
    if (index + 1 >= lines.size() || lines[index].find('|') == std::string_view::npos) {
        return false;
    }
    return parse_table_separator(lines[index + 1], alignments);
}

bool starts_new_block(std::span<const std::string> lines, std::size_t index) {
    const std::string_view line = lines[index];
    if (is_blank(line)) {
        return true;
    }
    FenceInfo fence;
    if (parse_fence_open(line, fence)) {
        return true;
    }
    std::uint8_t level = 0;
    std::string_view text;
    if (parse_atx_heading(line, level, text) || is_horizontal_rule(line) ||
        parse_blockquote_line(line, level, text) || is_link_definition(line)) {
        return true;
    }
    ListStart list;
    if (parse_list_start(line, list)) {
        return true;
    }
    std::vector<TableAlign> alignments;
    return starts_table(lines, index, alignments);
}

}  // namespace

MarkdownDocument parse_markdown(std::span<const std::string> lines) {
    MarkdownDocument doc;
    ParseLimits state;
    std::size_t i = 0;

    // Optional YAML (---) or TOML (+++) front matter on the very first line.
    if (!lines.empty()) {
        const std::string_view first = trim_end(lines[0]);
        if (first == "---" || first == "+++") {
            const std::size_t limit = std::min(lines.size(), kMaxFrontMatterLines + 1);
            for (std::size_t close = 1; close < limit; ++close) {
                const std::string_view end_line = trim_end(lines[close]);
                if (end_line == first || (first == "---" && end_line == "...")) {
                    i = close + 1;
                    break;
                }
            }
        }
    }

    const auto append_code_line = [&](MarkdownBlock& block, std::string_view raw_line) {
        if (block.code_lines.size() >= nordend::text::kMaxMarkdownCodeLines || state.budget == 0) {
            state.truncated = true;
            return;
        }
        if (raw_line.empty()) {
            block.code_lines.emplace_back();
            return;
        }
        const std::string_view raw = cut_utf8(raw_line, state.budget);
        if (raw.size() < raw_line.size()) {
            state.truncated = true;
        }
        if (raw.empty()) {
            state.budget = 0;
            state.truncated = true;
            return;
        }
        std::string clean = sanitize_piece(raw);
        state.budget -= clean.size();
        block.code_lines.push_back(std::move(clean));
    };

    bool after_blank = true;
    while (i < lines.size()) {
        const std::string_view line = lines[i];
        if (is_blank(line)) {
            after_blank = true;
            ++i;
            continue;
        }
        if (doc.blocks.size() >= nordend::text::kMaxMarkdownBlocks || state.budget == 0) {
            state.truncated = true;
            break;
        }

        // Link reference definition: omit from rendered view.
        if (is_link_definition(line)) {
            after_blank = false;
            ++i;
            continue;
        }

        // Fenced code block.
        FenceInfo fence;
        if (parse_fence_open(line, fence)) {
            MarkdownBlock block;
            block.kind = BlockKind::code_block;
            ++i;
            while (i < lines.size() && !is_fence_close(lines[i], fence.ch, fence.length)) {
                append_code_line(block, lines[i]);
                ++i;
            }
            if (i < lines.size()) {
                ++i;  // closing fence
            }
            if (!fence.language.empty()) {
                if (const Language* lang = language_for_fence(fence.language)) {
                    nordend::text::Text tmp;
                    tmp.lines = block.code_lines;
                    highlight(tmp, *lang);
                    block.code_spans = std::move(tmp.spans);
                    block.marker = std::string{language_name(*lang)};
                } else {
                    block.marker = sanitize_piece(fence.language);
                }
            }
            doc.blocks.push_back(std::move(block));
            after_blank = false;
            continue;
        }

        // ATX heading.
        std::uint8_t heading_level = 0;
        std::string_view heading_text;
        if (parse_atx_heading(line, heading_level, heading_text)) {
            MarkdownBlock block;
            block.kind = BlockKind::heading;
            block.level = heading_level;
            block.inlines = parse_inline(heading_text, state);
            doc.blocks.push_back(std::move(block));
            after_blank = false;
            ++i;
            continue;
        }

        // Horizontal rule.
        if (is_horizontal_rule(line)) {
            MarkdownBlock block;
            block.kind = BlockKind::rule;
            doc.blocks.push_back(std::move(block));
            after_blank = false;
            ++i;
            continue;
        }

        // Blockquote.
        std::uint8_t quote_depth = 0;
        std::string_view quote_part;
        if (parse_blockquote_line(line, quote_depth, quote_part)) {
            const std::size_t join_cap = state.budget + kJoinedSlackBytes;
            std::string joined;
            append_joined(joined, trim(quote_part), join_cap, state.truncated);
            ++i;
            while (i < lines.size()) {
                std::uint8_t next_depth = 0;
                std::string_view next_part;
                if (!parse_blockquote_line(lines[i], next_depth, next_part) ||
                    next_depth != quote_depth || is_blank(next_part)) {
                    break;
                }
                append_joined(joined, trim(next_part), join_cap, state.truncated);
                ++i;
            }
            if (!joined.empty()) {
                MarkdownBlock block;
                block.kind = BlockKind::blockquote;
                block.level = quote_depth;
                block.inlines = parse_inline(joined, state);
                doc.blocks.push_back(std::move(block));
            }
            after_blank = false;
            continue;
        }

        // List item (unordered, ordered, task, nested).
        ListStart list;
        if (parse_list_start(line, list)) {
            const std::size_t join_cap = state.budget + kJoinedSlackBytes;
            std::string joined;
            append_joined(joined, trim(list.content), join_cap, state.truncated);
            ++i;
            while (i < lines.size() && !starts_new_block(lines, i)) {
                append_joined(joined, trim(lines[i]), join_cap, state.truncated);
                ++i;
            }
            MarkdownBlock block;
            block.kind = BlockKind::list_item;
            block.level = list.level;
            block.task = list.task;
            block.marker = std::move(list.marker);
            block.inlines = parse_inline(joined, state);
            doc.blocks.push_back(std::move(block));
            after_blank = false;
            continue;
        }

        // GFM table.
        std::vector<TableAlign> alignments;
        if (starts_table(lines, i, alignments)) {
            MarkdownBlock block;
            block.kind = BlockKind::table;
            const std::size_t cols = alignments.size();
            block.alignments = std::move(alignments);
            const auto add_row = [&](std::string_view row_line) {
                if (block.table_rows.size() >= nordend::text::kMaxMarkdownTableRows ||
                    cols > nordend::text::kMaxMarkdownTotalTableCells - state.total_table_cells ||
                    state.budget == 0) {
                    state.truncated = true;
                    return false;
                }
                const std::vector<std::string> raw_cells = split_table_row(row_line);
                std::vector<std::vector<InlineRun>> row;
                row.reserve(cols);
                for (std::size_t c = 0; c < cols; ++c) {
                    if (c < raw_cells.size()) {
                        row.push_back(parse_inline(raw_cells[c], state));
                    } else {
                        row.emplace_back();
                    }
                }
                state.total_table_cells += cols;
                block.table_rows.push_back(std::move(row));
                return true;
            };
            const bool had_header = add_row(lines[i]);
            i += 2;  // header + separator
            while (i < lines.size() && !is_blank(lines[i]) &&
                   lines[i].find('|') != std::string_view::npos) {
                FenceInfo maybe_fence;
                if (parse_fence_open(lines[i], maybe_fence)) {
                    break;
                }
                if (!had_header || !add_row(lines[i])) {
                    ++i;
                    while (i < lines.size() && !is_blank(lines[i]) &&
                           lines[i].find('|') != std::string_view::npos) {
                        ++i;
                    }
                    break;
                }
                ++i;
            }
            if (!block.table_rows.empty()) {
                doc.blocks.push_back(std::move(block));
            }
            after_blank = false;
            continue;
        }

        // Indented code block (4+ leading spaces after a blank line or at start of document).
        if (after_blank && leading_spaces(line) >= 4) {
            MarkdownBlock block;
            block.kind = BlockKind::code_block;
            while (i < lines.size()) {
                if (is_blank(lines[i])) {
                    std::size_t look = i;
                    while (look < lines.size() && is_blank(lines[look])) {
                        ++look;
                    }
                    if (look >= lines.size() || leading_spaces(lines[look]) < 4) {
                        break;
                    }
                    const std::size_t blanks = look - i;
                    const std::size_t room =
                        block.code_lines.size() < nordend::text::kMaxMarkdownCodeLines
                            ? nordend::text::kMaxMarkdownCodeLines - block.code_lines.size()
                            : 0;
                    const std::size_t add = std::min(blanks, room);
                    block.code_lines.resize(block.code_lines.size() + add);
                    if (add < blanks) {
                        state.truncated = true;
                    }
                    i = look;
                    continue;
                }
                if (leading_spaces(lines[i]) < 4) {
                    break;
                }
                append_code_line(block, std::string_view{lines[i]}.substr(4));
                ++i;
            }
            while (!block.code_lines.empty() && block.code_lines.back().empty()) {
                block.code_lines.pop_back();
            }
            if (!block.code_lines.empty()) {
                doc.blocks.push_back(std::move(block));
            }
            after_blank = false;
            continue;
        }

        // Paragraph, or Setext heading if underlined by === or ---.
        const std::size_t join_cap = state.budget + kJoinedSlackBytes;
        std::string joined;
        append_joined(joined, trim(line), join_cap, state.truncated);
        ++i;
        std::uint8_t setext = 0;
        while (i < lines.size()) {
            const std::uint8_t underline = setext_level(lines[i]);
            if (underline != 0) {
                setext = underline;
                ++i;
                break;
            }
            if (starts_new_block(lines, i)) {
                break;
            }
            append_joined(joined, trim(lines[i]), join_cap, state.truncated);
            ++i;
        }
        MarkdownBlock block;
        if (setext != 0) {
            block.kind = BlockKind::heading;
            block.level = setext;
        } else {
            block.kind = BlockKind::paragraph;
        }
        block.inlines = parse_inline(joined, state);
        doc.blocks.push_back(std::move(block));
        after_blank = false;
    }

    doc.truncated = state.truncated;
    return doc;
}

}  // namespace nordend::formats::text
