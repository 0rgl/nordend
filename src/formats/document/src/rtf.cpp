#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "output.hpp"

namespace nordend::formats::document {
namespace {

constexpr std::size_t kMaxRtfInput = std::size_t{2} * 1024 * 1024;
constexpr std::size_t kMaxRtfDepth = 64;

constexpr std::array<std::string_view, 27> kSkipDestinations{
    "fonttbl",
    "colortbl",
    "stylesheet",
    "info",
    "pict",
    "object",
    "header",
    "footer",
    "headerl",
    "headerr",
    "headerf",
    "footerl",
    "footerr",
    "footerf",
    "fldinst",
    "listtable",
    "listoverridetable",
    "revtbl",
    "rsidtbl",
    "generator",
    "themedata",
    "colorschememapping",
    "datastore",
    "latentstyles",
    "xmlnstbl",
    "pnseclvl",
    "mmathPr",
};

bool is_skip_destination(std::string_view word) noexcept {
    return std::ranges::find(kSkipDestinations, word) != kSkipDestinations.end();
}

bool is_ascii_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool is_ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

struct GroupState {
    bool skip{false};
    int uc{1};
};

}  // namespace

nordend::text::Loaded read_rtf(int fd, const nordend::text::Limits& limits) {
    const std::size_t scaled =
        limits.max_bytes >= kMaxRtfInput / 8 ? kMaxRtfInput : limits.max_bytes * 8;
    const std::size_t input_limit =
        std::min<std::size_t>(kMaxRtfInput, std::max<std::size_t>(scaled, 65'536));
    std::vector<std::uint8_t> raw;
    bool more = false;
    if (!read_prefix(fd, input_limit, raw, more)) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = std::error_code{errno, std::generic_category()}.message(),
                .text = {}};
    }
    const std::string_view data{reinterpret_cast<const char*>(raw.data()), raw.size()};  // NOLINT
    std::size_t pos = 0;
    while (pos < data.size() &&
           (data[pos] == ' ' || data[pos] == '\t' || data[pos] == '\r' || data[pos] == '\n')) {
        ++pos;
    }
    if (!data.substr(pos).starts_with("{\\rtf")) {
        return {.failure = nordend::text::Failure::unreadable,
                .detail = core::translatable("the file could not be read"),
                .text = {}};
    }

    TextBuilder builder{limits, "RTF"};
    if (more) {
        builder.mark_truncated();
    }

    std::vector<GroupState> stack;
    stack.reserve(16);
    GroupState state;
    bool ignorable_next = false;
    int skip_chars = 0;
    std::string paragraph;

    const std::size_t flush_at =
        std::min<std::size_t>(65'536, std::max<std::size_t>(limits.max_bytes, 4096));
    const auto flush_paragraph = [&] {
        if (!paragraph.empty()) {
            builder.add_paragraph(paragraph);
            paragraph.clear();
        }
    };

    while (pos < data.size() && !builder.full()) {
        if (paragraph.size() >= flush_at &&
            (paragraph.back() == ' ' || paragraph.size() >= flush_at + 256)) {
            flush_paragraph();
            if (builder.full()) {
                break;
            }
        }
        const char c = data[pos++];
        if (c == '{') {
            if (stack.size() >= kMaxRtfDepth) {
                break;
            }
            stack.push_back(state);
            ignorable_next = false;
            continue;
        }
        if (c == '}') {
            if (!stack.empty()) {
                state = stack.back();
                stack.pop_back();
            }
            ignorable_next = false;
            skip_chars = 0;
            continue;
        }
        if (c == '\r' || c == '\n') {
            continue;
        }
        if (c == '\\') {
            if (pos >= data.size()) {
                break;
            }
            const char next = data[pos++];
            if (next == '*') {
                ignorable_next = true;
                continue;
            }
            if (next == '\'' && pos + 1 < data.size()) {
                const int hi = hex_digit(data[pos]);
                const int lo = hex_digit(data[pos + 1]);
                if (hi >= 0 && lo >= 0) {
                    pos += 2;
                    if (skip_chars > 0) {
                        --skip_chars;
                    } else if (!state.skip) {
                        append_cp1252(paragraph,
                                      static_cast<std::uint8_t>((static_cast<unsigned>(hi) << 4U) |
                                                                static_cast<unsigned>(lo)));
                    }
                    continue;
                }
            }
            if (next == '\\' || next == '{' || next == '}') {
                if (skip_chars > 0) {
                    --skip_chars;
                } else if (!state.skip) {
                    paragraph.push_back(next);
                }
                continue;
            }
            if (next == '~') {
                if (!state.skip) {
                    paragraph.push_back(' ');
                }
                continue;
            }
            if (next == '_') {
                if (!state.skip) {
                    paragraph.push_back('-');
                }
                continue;
            }
            if (next == '\r' || next == '\n') {
                if (!state.skip) {
                    flush_paragraph();
                }
                continue;
            }
            if (!is_ascii_alpha(next)) {
                continue;  // other control symbol
            }
            const std::size_t word_start = pos - 1;
            while (pos < data.size() && is_ascii_alpha(data[pos])) {
                ++pos;
            }
            const std::string_view word = data.substr(word_start, pos - word_start);
            bool has_param = false;
            bool neg = false;
            std::int64_t param = 0;
            if (pos < data.size() && data[pos] == '-') {
                neg = true;
                ++pos;
            }
            while (pos < data.size() && is_ascii_digit(data[pos])) {
                has_param = true;
                if (param < 1'000'000) {
                    param = (param * 10) + (data[pos] - '0');
                }
                ++pos;
            }
            if (neg) {
                param = -param;
            }
            if (pos < data.size() && data[pos] == ' ') {
                ++pos;  // delimiter space belongs to the control word
            }
            if (ignorable_next) {
                ignorable_next = false;
                state.skip = true;
                continue;
            }
            if (is_skip_destination(word)) {
                state.skip = true;
                continue;
            }
            if (word == "uc" && has_param) {
                state.uc = static_cast<int>(std::clamp<std::int64_t>(param, 0, 16));
                continue;
            }
            if (state.skip) {
                continue;
            }
            if (word == "u" && has_param) {
                std::int64_t cp = param;
                if (cp < 0) {
                    cp += 65536;
                }
                if (cp > 0 && cp <= 0x10FFFF) {
                    append_utf8(paragraph, static_cast<std::uint32_t>(cp));
                }
                skip_chars = state.uc;
            } else if (word == "par" || word == "line" || word == "page" || word == "row") {
                flush_paragraph();
            } else if (word == "tab" || word == "cell") {
                paragraph.push_back(' ');
            } else if (word == "emdash") {
                append_utf8(paragraph, 0x2014U);
            } else if (word == "endash") {
                append_utf8(paragraph, 0x2013U);
            } else if (word == "lquote") {
                append_utf8(paragraph, 0x2018U);
            } else if (word == "rquote") {
                append_utf8(paragraph, 0x2019U);
            } else if (word == "ldblquote") {
                append_utf8(paragraph, 0x201CU);
            } else if (word == "rdblquote") {
                append_utf8(paragraph, 0x201DU);
            } else if (word == "bullet") {
                append_utf8(paragraph, 0x2022U);
            }
            continue;
        }
        ignorable_next = false;
        if (skip_chars > 0) {
            --skip_chars;
            continue;
        }
        if (!state.skip) {
            append_cp1252(paragraph, static_cast<unsigned char>(c));
        }
    }
    if (!builder.full()) {
        flush_paragraph();
    }
    return {.failure = nordend::text::Failure::none, .detail = {}, .text = builder.finish()};
}

}  // namespace nordend::formats::document
