#include "nordend/core/utf8.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include <doctest/doctest.h>

namespace {

using nordend::core::valid_utf8;

struct Case {
    const char* name;
    std::string_view input;
    bool expected;
};

// Independent code-point-based RFC 3629 reference for cross-checking edge cases.
bool reference_valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80U) {
            ++i;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t point = 0;
        std::uint32_t least = 0;
        if ((lead & 0xE0U) == 0xC0U) {
            length = 2;
            point = lead & 0x1FU;
            least = 0x80U;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length = 3;
            point = lead & 0x0FU;
            least = 0x800U;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length = 4;
            point = lead & 0x07U;
            least = 0x10000U;
        } else {
            return false;
        }
        if (text.size() - i < length) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            point = (point << 6U) | (next & 0x3FU);
        }
        if (point < least || point > 0x10FFFFU || (point >= 0xD800U && point <= 0xDFFFU)) {
            return false;
        }
        i += length;
    }
    return true;
}

}  // namespace

TEST_CASE("utf8: RFC 3629 table of valid and invalid sequences") {
    constexpr std::string_view nul_only{"\0", 1};
    constexpr std::string_view nul_inside{"ab\0cd", 5};
    constexpr std::string_view nul_in_eight{"abcdefg\0", 8};
    constexpr std::string_view nul_start_eight{"\0abcdefg", 8};

    const std::array<Case, 58> cases{{
        // Empty and ASCII (including 8-byte fast-path boundaries).
        {.name = "empty", .input = "", .expected = true},
        {.name = "ascii 1", .input = "a", .expected = true},
        {.name = "ascii 7", .input = "1234567", .expected = true},
        {.name = "ascii 8", .input = "12345678", .expected = true},
        {.name = "ascii 9", .input = "123456789", .expected = true},
        {.name = "ascii 16", .input = "0123456789abcdef", .expected = true},
        {.name = "ascii 17", .input = "0123456789abcdefg", .expected = true},
        {.name = "ascii U+007F", .input = "\x7F", .expected = true},

        // NUL is valid UTF-8 per RFC 3629 (callers that forbid NUL check it separately).
        {.name = "NUL alone", .input = nul_only, .expected = true},
        {.name = "NUL inside", .input = nul_inside, .expected = true},
        {.name = "NUL at end of 8-byte block", .input = nul_in_eight, .expected = true},
        {.name = "NUL at start of 8-byte block", .input = nul_start_eight, .expected = true},

        // Valid 2-, 3-, and 4-byte sequences and boundaries.
        {.name = "2-byte min U+0080", .input = "\xC2\x80", .expected = true},
        {.name = "2-byte latin", .input = "citt\xC3\xA0", .expected = true},
        {.name = "2-byte max U+07FF", .input = "\xDF\xBF", .expected = true},
        {.name = "3-byte min U+0800", .input = "\xE0\xA0\x80", .expected = true},
        {.name = "3-byte euro U+20AC", .input = "\xE2\x82\xAC", .expected = true},
        {.name = "3-byte before surrogates U+D7FF", .input = "\xED\x9F\xBF", .expected = true},
        {.name = "3-byte after surrogates U+E000", .input = "\xEE\x80\x80", .expected = true},
        {.name = "3-byte max U+FFFF", .input = "\xEF\xBF\xBF", .expected = true},
        {.name = "4-byte min U+10000", .input = "\xF0\x90\x80\x80", .expected = true},
        {.name = "4-byte emoji U+1F600", .input = "\xF0\x9F\x98\x80", .expected = true},
        {.name = "4-byte max U+10FFFF", .input = "\xF4\x8F\xBF\xBF", .expected = true},
        {.name = "mixed long ASCII + multibyte",
         .input = "0123456789abcdef\xC3\xA9ghijklmn\xE2\x82\xACopqrstuv\xF0\x9F\x98\x80wxyz",
         .expected = true},

        // Overlong encodings.
        {.name = "overlong C0 80 (NUL)", .input = "\xC0\x80", .expected = false},
        {.name = "overlong C0 AF (/)", .input = "\xC0\xAF", .expected = false},
        {.name = "overlong C1 BF (U+007F)", .input = "\xC1\xBF", .expected = false},
        {.name = "overlong E0 80 80", .input = "\xE0\x80\x80", .expected = false},
        {.name = "overlong E0 9F BF (U+07FF)", .input = "\xE0\x9F\xBF", .expected = false},
        {.name = "overlong F0 80 80 80", .input = "\xF0\x80\x80\x80", .expected = false},
        {.name = "overlong F0 8F BF BF (U+FFFF)", .input = "\xF0\x8F\xBF\xBF", .expected = false},

        // UTF-16 surrogates.
        {.name = "surrogate U+D800", .input = "\xED\xA0\x80", .expected = false},
        {.name = "surrogate U+DBFF", .input = "\xED\xAF\xBF", .expected = false},
        {.name = "surrogate U+DC00", .input = "\xED\xB0\x80", .expected = false},
        {.name = "surrogate U+DFFF", .input = "\xED\xBF\xBF", .expected = false},

        // Above U+10FFFF and invalid lead bytes F5..FF.
        {.name = "above max U+110000 (F4 90 80 80)",
         .input = "\xF4\x90\x80\x80",
         .expected = false},
        {.name = "above max F4 BF BF BF", .input = "\xF4\xBF\xBF\xBF", .expected = false},
        {.name = "invalid lead F5 + 2 cont", .input = "\xF5\x80\x80", .expected = false},
        {.name = "invalid lead F5 + 3 cont", .input = "\xF5\x80\x80\x80", .expected = false},
        {.name = "invalid lead F7 + 3 cont", .input = "\xF7\xBF\xBF\xBF", .expected = false},
        {.name = "invalid lead F8 + 2 cont", .input = "\xF8\x80\x80", .expected = false},
        {.name = "invalid lead FE", .input = "\xFE", .expected = false},
        {.name = "invalid lead FF + 2 cont", .input = "\xFF\x80\x80", .expected = false},

        // Stray continuation bytes and malformed continuations.
        {.name = "stray continuation 80", .input = "\x80", .expected = false},
        {.name = "stray continuation BF", .input = "\xBF", .expected = false},
        {.name = "bad 2-byte continuation", .input = "\xC2\x41", .expected = false},
        {.name = "bad 3-byte 2nd continuation", .input = "\xE2\x41\x80", .expected = false},
        {.name = "bad 3-byte continuation", .input = "\xE2\x82\x41", .expected = false},
        {.name = "bad 3-byte continuation >= C0", .input = "\xE2\x82\xC0", .expected = false},
        {.name = "bad 4-byte 2nd continuation", .input = "\xF0\x41\x80\x80", .expected = false},
        {.name = "bad 4-byte 3rd continuation", .input = "\xF0\x90\x41\x80", .expected = false},
        {.name = "bad 4-byte continuation", .input = "\xF0\x9F\x98\x41", .expected = false},

        // Truncated sequences.
        {.name = "truncated 2-byte", .input = "\xC2", .expected = false},
        {.name = "truncated 3-byte (1)", .input = "\xE0", .expected = false},
        {.name = "truncated 3-byte (2)", .input = "\xE0\xA0", .expected = false},
        {.name = "truncated 4-byte (1)", .input = "\xF0", .expected = false},
        {.name = "truncated 4-byte (2)", .input = "\xF0\x90", .expected = false},
        {.name = "truncated 4-byte (3)", .input = "\xF4\x8F\xBF", .expected = false},
    }};

    for (const Case& entry : cases) {
        CAPTURE(entry.name);
        CHECK(valid_utf8(entry.input) == entry.expected);
        CHECK(reference_valid_utf8(entry.input) == entry.expected);
    }

    // All invalid lead bytes 0xF5..0xFF must be rejected alone and with 2 or 3 continuation bytes.
    for (unsigned lead = 0xF5U; lead <= 0xFFU; ++lead) {
        const auto ch = static_cast<char>(lead);
        const std::string one{ch};
        const std::string three{ch, '\x80', '\x80'};
        const std::string four{ch, '\x80', '\x80', '\x80'};
        CHECK_FALSE(valid_utf8(one));
        CHECK_FALSE(valid_utf8(three));
        CHECK_FALSE(valid_utf8(four));
    }

    // Span overload and default-constructed null/empty views.
    CHECK(valid_utf8(std::string_view{}));
    CHECK(valid_utf8(std::span<const std::uint8_t>{}));
    const std::array<std::uint8_t, 4> valid_bytes{0xF0U, 0x9FU, 0x98U, 0x80U};
    const std::array<std::uint8_t, 3> invalid_bytes{0xF5U, 0x80U, 0x80U};
    CHECK(valid_utf8(std::span<const std::uint8_t>{valid_bytes}));
    CHECK_FALSE(valid_utf8(std::span<const std::uint8_t>{invalid_bytes}));
}

TEST_CASE("utf8: 8-byte ASCII fast path handles every alignment and tail offset") {
    for (std::size_t prefix = 0; prefix <= 16; ++prefix) {
        const std::string head(prefix, 'a');
        CHECK(valid_utf8(head));
        CHECK(valid_utf8(head + "\xC3\xA9" + "0123456789"));
        CHECK(valid_utf8(head + "\xE2\x82\xAC" + "0123456789"));
        CHECK(valid_utf8(head + "\xF4\x8F\xBF\xBF" + "0123456789"));
        CHECK_FALSE(valid_utf8(head + "\xFF"));
        CHECK_FALSE(valid_utf8(head + "\xF5\x80\x80" + "0123456789"));
        CHECK_FALSE(valid_utf8(head + "\xED\xA0\x80" + "0123456789"));
        CHECK_FALSE(valid_utf8(head + "\xF4\x90\x80\x80" + "0123456789"));
    }
}

TEST_CASE("utf8: exhaustive 1-byte and 2-byte inputs match reference") {
    for (unsigned b0 = 0; b0 < 256U; ++b0) {
        const std::array<char, 1> one{static_cast<char>(b0)};
        const std::string_view sv1{one.data(), one.size()};
        REQUIRE(valid_utf8(sv1) == reference_valid_utf8(sv1));
        for (unsigned b1 = 0; b1 < 256U; ++b1) {
            const std::array<char, 2> two{static_cast<char>(b0), static_cast<char>(b1)};
            const std::string_view sv2{two.data(), two.size()};
            REQUIRE(valid_utf8(sv2) == reference_valid_utf8(sv2));
        }
    }
}

TEST_CASE("utf8: case folding and glob matching work over whole UTF-8 chars and invalid bytes") {
    using nordend::core::fold_utf8;
    using nordend::core::glob_match_utf8;
    using nordend::core::is_ascii;

    CHECK(is_ascii("P1000123.ORF"));
    CHECK_FALSE(is_ascii("ŁÓDŹ.jpg"));

    CHECK(fold_utf8("P1.ORF") == "p1.orf");
    CHECK(fold_utf8("ŁÓDŹ.jpg") == "łódź.jpg");
    CHECK(fold_utf8("ÄÖÜ") == "äöü");
    // Invalid UTF-8 bytes are preserved verbatim while surrounding valid characters fold.
    const std::string bad_upper = std::string{"CAF\xFF"} + "Ł";
    const std::string bad_lower = std::string{"caf\xFF"} + "ł";
    CHECK(fold_utf8(bad_upper) == bad_lower);

    // '?' matches a whole UTF-8 character, not a single byte.
    CHECK(glob_match_utf8("k?t.jpg", "kąt.jpg"));
    CHECK(glob_match_utf8("k?t.jpg", "kot.jpg"));
    CHECK_FALSE(glob_match_utf8("k?t.jpg", "kt.jpg"));
    CHECK_FALSE(glob_match_utf8("k?t.jpg", "kaat.jpg"));
    CHECK(glob_match_utf8("?a", "😀a"));

    // Case-insensitive globs across non-ASCII letters, brackets and POSIX classes.
    CHECK(glob_match_utf8("*łódź*.jpg", "ŁÓDŹ.JPG"));
    CHECK(glob_match_utf8("*ŁÓDŹ*", "w_łódź_1.txt"));
    CHECK(glob_match_utf8("[ąć]*", "Ćma.txt"));
    CHECK(glob_match_utf8("[!a]*", "beta.txt"));
    CHECK_FALSE(glob_match_utf8("[!a]*", "Alpha.txt"));
    CHECK(glob_match_utf8("[[:digit:]]*.txt", "123.txt"));
    CHECK_FALSE(glob_match_utf8("[[:digit:]]*.txt", "abc.txt"));
    CHECK(glob_match_utf8("foto[*", "foto[1.jpg"));
    CHECK_FALSE(glob_match_utf8("foto[*", "foto1.jpg"));
    CHECK(glob_match_utf8("[]a]*", "]x"));

    // Invalid UTF-8 bytes still match wildcards and identical raw bytes.
    const std::string bad_name = std::string{"caf\xFF"} + "E.txt";
    CHECK(glob_match_utf8("caf?e.txt", bad_name));
    CHECK(glob_match_utf8("*.txt", bad_name));
    CHECK(glob_match_utf8(std::string{"caf\xFF"} + "e.txt", bad_name));
    CHECK_FALSE(glob_match_utf8(std::string{"caf\xFE"} + "e.txt", bad_name));
}
