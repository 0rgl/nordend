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

// Windows-1250 and Windows-1251 bytes 0x80..0xFF mapped to Unicode code points (0 for undefined).
constexpr std::array<std::uint16_t, 128> kCp1250{
    0x20AC, 0x0000, 0x201A, 0x0000, 0x201E, 0x2026, 0x2020, 0x2021, 0x0000, 0x2030, 0x0160, 0x2039,
    0x015A, 0x0164, 0x017D, 0x0179, 0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x0000, 0x2122, 0x0161, 0x203A, 0x015B, 0x0165, 0x017E, 0x017A, 0x00A0, 0x02C7, 0x02D8, 0x0141,
    0x00A4, 0x0104, 0x00A6, 0x00A7, 0x00A8, 0x00A9, 0x015E, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x017B,
    0x00B0, 0x00B1, 0x02DB, 0x0142, 0x00B4, 0x00B5, 0x00B6, 0x00B7, 0x00B8, 0x0105, 0x015F, 0x00BB,
    0x013D, 0x02DD, 0x013E, 0x017C, 0x0154, 0x00C1, 0x00C2, 0x0102, 0x00C4, 0x0139, 0x0106, 0x00C7,
    0x010C, 0x00C9, 0x0118, 0x00CB, 0x011A, 0x00CD, 0x00CE, 0x010E, 0x0110, 0x0143, 0x0147, 0x00D3,
    0x00D4, 0x0150, 0x00D6, 0x00D7, 0x0158, 0x016E, 0x00DA, 0x0170, 0x00DC, 0x00DD, 0x0162, 0x00DF,
    0x0155, 0x00E1, 0x00E2, 0x0103, 0x00E4, 0x013A, 0x0107, 0x00E7, 0x010D, 0x00E9, 0x0119, 0x00EB,
    0x011B, 0x00ED, 0x00EE, 0x010F, 0x0111, 0x0144, 0x0148, 0x00F3, 0x00F4, 0x0151, 0x00F6, 0x00F7,
    0x0159, 0x016F, 0x00FA, 0x0171, 0x00FC, 0x00FD, 0x0163, 0x02D9,
};

constexpr std::array<std::uint16_t, 128> kCp1251{
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039,
    0x040A, 0x040C, 0x040B, 0x040F, 0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x0000, 0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F, 0x00A0, 0x040E, 0x045E, 0x0408,
    0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407,
    0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7, 0x0451, 0x2116, 0x0454, 0x00BB,
    0x0458, 0x0405, 0x0455, 0x0457, 0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
    0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F, 0x0420, 0x0421, 0x0422, 0x0423,
    0x0424, 0x0425, 0x0426, 0x0427, 0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437, 0x0438, 0x0439, 0x043A, 0x043B,
    0x043C, 0x043D, 0x043E, 0x043F, 0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
    0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
};

void append_rtf_byte(std::string& out, std::uint8_t byte, int codepage) {
    if (byte < 0x80U) {
        out.push_back(static_cast<char>(byte));
        return;
    }
    if (codepage == 1250) {
        const std::uint16_t mapped = kCp1250.at(byte - 0x80U);
        append_utf8(out, mapped != 0 ? std::uint32_t{mapped} : std::uint32_t{byte});
        return;
    }
    if (codepage == 1251) {
        const std::uint16_t mapped = kCp1251.at(byte - 0x80U);
        append_utf8(out, mapped != 0 ? std::uint32_t{mapped} : std::uint32_t{byte});
        return;
    }
    append_cp1252(out, byte);
}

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
    int codepage = 1252;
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
                        append_rtf_byte(
                            paragraph,
                            static_cast<std::uint8_t>((static_cast<unsigned>(hi) << 4U) |
                                                      static_cast<unsigned>(lo)),
                            codepage);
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
            if (word == "ansicpg" && has_param) {
                codepage = static_cast<int>(std::clamp<std::int64_t>(param, 0, 65535));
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
            append_rtf_byte(paragraph, static_cast<unsigned char>(c), codepage);
        }
    }
    if (!builder.full()) {
        flush_paragraph();
    }
    return {.failure = nordend::text::Failure::none, .detail = {}, .text = builder.finish()};
}

}  // namespace nordend::formats::document
