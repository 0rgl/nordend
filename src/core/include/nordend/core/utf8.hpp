#pragma once

#include <algorithm>
#include <array>
#include <clocale>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <span>
#include <string>
#include <string_view>

namespace nordend::core {

// True when every byte in text is ASCII (< 0x80). Uses an 8-byte fast path.
[[nodiscard]] inline bool is_ascii(std::string_view text) noexcept {
    const std::size_t size = text.size();
    const char* const data = text.data();
    std::size_t i = 0;
    if (size >= sizeof(std::uint64_t)) {
        const std::size_t fast_end = size - sizeof(std::uint64_t);
        while (i <= fast_end) {
            std::uint64_t word = 0;
            std::memcpy(&word, data + i, sizeof(word));
            if ((word & 0x8080808080808080ULL) != 0U) {
                return false;
            }
            i += sizeof(std::uint64_t);
        }
    }
    for (; i < size; ++i) {
        if ((static_cast<unsigned char>(data[i]) & 0x80U) != 0U) {
            return false;
        }
    }
    return true;
}

// True when a and b match byte-for-byte, ignoring ASCII letter case.
[[nodiscard]] inline bool equals_ascii_ignore_case(std::string_view a,
                                                   std::string_view b) noexcept {
    const auto lower = [](char c) noexcept {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::ranges::equal(a, b, [&](char x, char y) noexcept { return lower(x) == lower(y); });
}

// Decodes the UTF-8 character at text[at] and advances at past it. A byte that does not start
// valid UTF-8 yields a sentinel past Unicode (0x110000 + byte) so it matches only itself.
[[nodiscard]] inline char32_t next_utf8_codepoint(std::string_view text, std::size_t& at) noexcept {
    const auto lead = static_cast<unsigned char>(text[at++]);
    if (lead < 0x80U) {
        return lead;
    }
    const char32_t invalid = 0x110000U + lead;
    if (lead < 0xC2U || lead > 0xF4U) {
        return invalid;
    }
    std::size_t more = 1;
    if (lead >= 0xF0U) {
        more = 3;
    } else if (lead >= 0xE0U) {
        more = 2;
    }
    if (text.size() - at < more) {
        return invalid;
    }
    char32_t code = lead & (0x3FU >> more);
    for (std::size_t i = 0; i < more; ++i) {
        const auto next = static_cast<unsigned char>(text[at + i]);
        if ((next & 0xC0U) != 0x80U) {
            return invalid;
        }
        code = (code << 6U) | (next & 0x3FU);
    }
    constexpr std::array<char32_t, 4> kLeast{0, 0x80U, 0x800U, 0x10000U};
    if (code < kLeast.at(more) || code > 0x10FFFFU || (code >= 0xD800U && code <= 0xDFFFU)) {
        return invalid;
    }
    at += more;
    return code;
}

inline void append_utf8_codepoint(std::string& out, char32_t code) {
    if (code < 0x80U) {
        out.push_back(static_cast<char>(code));
    } else if (code < 0x800U) {
        out.push_back(static_cast<char>(0xC0U | (code >> 6U)));
        out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    } else if (code < 0x10000U) {
        out.push_back(static_cast<char>(0xE0U | (code >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    } else if (code <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | (code >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((code >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    }
}

namespace detail {

[[nodiscard]] inline locale_t utf8_ctype_locale() noexcept {
    static const locale_t kUtf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    return kUtf8;
}

[[nodiscard]] inline bool matches_posix_class(std::string_view name, char32_t code) noexcept {
    if (code > 0x10FFFFU) {
        return false;
    }
    if (name == "digit") {
        return code >= '0' && code <= '9';
    }
    if (name == "xdigit") {
        return (code >= '0' && code <= '9') || (code >= 'a' && code <= 'f') ||
               (code >= 'A' && code <= 'F');
    }
    const locale_t loc = utf8_ctype_locale();
    const auto wide = static_cast<wint_t>(code);
    if (name == "space") {
        return (loc != nullptr ? iswspace_l(wide, loc) : iswspace(wide)) != 0;
    }
    if (name == "blank") {
        return (loc != nullptr ? iswblank_l(wide, loc) : iswblank(wide)) != 0;
    }
    if (name == "alpha") {
        return (loc != nullptr ? iswalpha_l(wide, loc) : iswalpha(wide)) != 0;
    }
    if (name == "alnum") {
        return (loc != nullptr ? iswalnum_l(wide, loc) : iswalnum(wide)) != 0;
    }
    if (name == "lower" || name == "upper") {
        return loc != nullptr ? (iswlower_l(wide, loc) != 0 || iswupper_l(wide, loc) != 0)
                              : (iswlower(wide) != 0 || iswupper(wide) != 0);
    }
    if (name == "punct") {
        return (loc != nullptr ? iswpunct_l(wide, loc) : iswpunct(wide)) != 0;
    }
    if (name == "graph") {
        return (loc != nullptr ? iswgraph_l(wide, loc) : iswgraph(wide)) != 0;
    }
    if (name == "print") {
        return (loc != nullptr ? iswprint_l(wide, loc) : iswprint(wide)) != 0;
    }
    if (name == "cntrl") {
        return (loc != nullptr ? iswcntrl_l(wide, loc) : iswcntrl(wide)) != 0;
    }
    return false;
}

}  // namespace detail

// Case-folds one Unicode code point (C.UTF-8 locale); ASCII uses a fast path and invalid UTF-8
// byte sentinels (> U+10FFFF) stay untouched.
[[nodiscard]] inline char32_t fold_codepoint(char32_t code) noexcept {
    if (code < 0x80U) {
        return code >= 'A' && code <= 'Z' ? code + ('a' - 'A') : code;
    }
    if (code > 0x10FFFFU) {
        return code;
    }
    const locale_t loc = detail::utf8_ctype_locale();
    const auto wide = static_cast<wint_t>(code);
    const wint_t folded = loc != nullptr ? towlower_l(wide, loc) : towlower(wide);
    return folded <= 0x10FFFFU ? static_cast<char32_t>(folded) : code;
}

// Writes case-folded UTF-8 into out, keeping an ASCII fast path and leaving invalid UTF-8 bytes
// intact.
inline void fold_utf8_into(std::string_view text, std::string& out) {
    out.clear();
    if (is_ascii(text)) {
        out.resize(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            out[i] = c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
        }
        return;
    }
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t code = next_utf8_codepoint(text, at);
        if (code < 0x80U) {
            const auto c = static_cast<char>(code);
            out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c);
        } else if (code > 0x10FFFFU) {
            out.push_back(text[start]);
        } else {
            const char32_t folded = fold_codepoint(code);
            if (folded == code) {
                out.append(text.data() + start, at - start);
            } else {
                append_utf8_codepoint(out, folded);
            }
        }
    }
}

[[nodiscard]] inline std::string fold_utf8(std::string_view text) {
    std::string out;
    fold_utf8_into(text, out);
    return out;
}

namespace detail {

template <bool Ascii>
[[nodiscard]] inline bool glob_match_impl(std::string_view pattern,
                                          std::string_view text) noexcept {
    const auto next_unit = [](std::string_view s, std::size_t& idx) noexcept -> char32_t {
        if constexpr (Ascii) {
            return static_cast<unsigned char>(s[idx++]);
        } else {
            return next_utf8_codepoint(s, idx);
        }
    };
    const auto fold_unit = [](char32_t c) noexcept -> char32_t {
        if constexpr (Ascii) {
            return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
        } else {
            return fold_codepoint(c);
        }
    };

    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;

    while (t < text.size()) {
        if (p < pattern.size()) {
            const char pc = pattern[p];
            if (pc == '*') {
                while (p < pattern.size() && pattern[p] == '*') {
                    ++p;
                }
                star_p = p;
                star_t = t;
                continue;
            }
            if (pc == '?') {
                ++p;
                (void)next_unit(text, t);
                continue;
            }
            if (pc == '[') {
                std::size_t next_t = t;
                const char32_t tc = next_unit(text, next_t);
                const char32_t ftc = fold_unit(tc);
                std::size_t q = p + 1;
                bool negate = false;
                if (q < pattern.size() && (pattern[q] == '!' || pattern[q] == '^')) {
                    negate = true;
                    ++q;
                }
                bool matched = false;
                bool first = true;
                bool closed = false;
                while (q < pattern.size()) {
                    if (!first && pattern[q] == ']') {
                        ++q;
                        closed = true;
                        break;
                    }
                    first = false;
                    if (pattern[q] == '[' && q + 1 < pattern.size() && pattern[q + 1] == ':') {
                        const std::size_t end = pattern.find(":]", q + 2);
                        if (end != std::string_view::npos) {
                            if (matches_posix_class(pattern.substr(q + 2, end - (q + 2)), tc)) {
                                matched = true;
                            }
                            q = end + 2;
                            continue;
                        }
                    }
                    if (pattern[q] == '\\' && q + 1 < pattern.size()) {
                        ++q;
                    }
                    const char32_t lo = next_unit(pattern, q);
                    if (q + 1 < pattern.size() && pattern[q] == '-' && pattern[q + 1] != ']') {
                        ++q;
                        if (pattern[q] == '\\' && q + 1 < pattern.size()) {
                            ++q;
                        }
                        const char32_t hi = next_unit(pattern, q);
                        const char32_t flo = fold_unit(lo);
                        const char32_t fhi = fold_unit(hi);
                        if ((lo <= hi && tc >= lo && tc <= hi) ||
                            (flo <= fhi && ftc >= flo && ftc <= fhi)) {
                            matched = true;
                        }
                    } else if (fold_unit(lo) == ftc) {
                        matched = true;
                    }
                }
                if (closed) {
                    if (matched != negate) {
                        p = q;
                        t = next_t;
                        continue;
                    }
                } else if (ftc == '[') {
                    ++p;
                    t = next_t;
                    continue;
                }
            } else {
                std::size_t next_p = p;
                if (pc == '\\') {
                    ++next_p;
                    if (next_p >= pattern.size()) {
                        return false;
                    }
                }
                const char32_t expected = fold_unit(next_unit(pattern, next_p));
                std::size_t next_t = t;
                const char32_t actual = fold_unit(next_unit(text, next_t));
                if (expected == actual) {
                    p = next_p;
                    t = next_t;
                    continue;
                }
            }
        }
        if (star_p != std::string_view::npos) {
            (void)next_unit(text, star_t);
            t = star_t;
            p = star_p;
            continue;
        }
        return false;
    }

    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

}  // namespace detail

// Case-insensitive glob match over whole UTF-8 characters (*, ?, [...], \x). Invalid UTF-8 bytes
// match as single units; pure ASCII inputs take an ASCII-only fast path.
[[nodiscard]] inline bool glob_match_utf8(std::string_view pattern,
                                          std::string_view text) noexcept {
    if (text.contains('\0') || pattern.contains('\0')) {
        return false;
    }
    if (is_ascii(pattern) && is_ascii(text)) {
        return detail::glob_match_impl<true>(pattern, text);
    }
    return detail::glob_match_impl<false>(pattern, text);
}

// RFC 3629 well-formed UTF-8 (no overlong encodings, UTF-16 surrogates, or code points past
// U+10FFFF). NUL (0x00) is valid UTF-8; callers that forbid NUL check it separately.
[[nodiscard]] inline bool valid_utf8(std::span<const std::uint8_t> bytes) noexcept {
    const std::size_t size = bytes.size();
    const std::uint8_t* const data = bytes.data();
    std::size_t i = 0;
    while (i < size) {
        const std::uint8_t b0 = data[i];
        if (b0 < 0x80U) {
            ++i;
            // Eight ASCII bytes at a time: most file names, configs and strings are ASCII.
            if (size >= sizeof(std::uint64_t)) {
                const std::size_t fast_end = size - sizeof(std::uint64_t);
                while (i <= fast_end) {
                    std::uint64_t word = 0;
                    std::memcpy(&word, data + i, sizeof(word));
                    if ((word & 0x8080808080808080ULL) != 0U) {
                        break;
                    }
                    i += sizeof(std::uint64_t);
                }
            }
            while (i < size && data[i] < 0x80U) {
                ++i;
            }
            continue;
        }
        if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if (size - i < 2 || (data[i + 1] & 0xC0U) != 0x80U) {
                return false;
            }
            i += 2;
            continue;
        }
        if (b0 >= 0xE0U && b0 <= 0xEFU) {
            if (size - i < 3) {
                return false;
            }
            const std::uint8_t b1 = data[i + 1];
            const std::uint8_t b2 = data[i + 2];
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) {
                return false;
            }
            if ((b0 == 0xE0U && b1 < 0xA0U) || (b0 == 0xEDU && b1 >= 0xA0U)) {
                return false;
            }
            i += 3;
            continue;
        }
        if (b0 >= 0xF0U && b0 <= 0xF4U) {
            if (size - i < 4) {
                return false;
            }
            const std::uint8_t b1 = data[i + 1];
            const std::uint8_t b2 = data[i + 2];
            const std::uint8_t b3 = data[i + 3];
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) {
                return false;
            }
            if ((b0 == 0xF0U && b1 < 0x90U) || (b0 == 0xF4U && b1 > 0x8FU)) {
                return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] inline bool valid_utf8(std::string_view text) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): raw UTF-8 bytes
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    return valid_utf8(std::span<const std::uint8_t>{bytes, text.size()});
}

}  // namespace nordend::core
