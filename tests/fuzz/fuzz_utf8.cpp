// Fuzzes core::valid_utf8 against both an independent RFC 3629 decoder and libc's mbrtowc in
// C.UTF-8 locale.
#include <array>
#include <clocale>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <limits>
#include <span>
#include <string_view>

#include "nordend/core/utf8.hpp"

namespace {

void require(bool condition) {
    if (!condition) {
        __builtin_trap();
    }
}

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

bool mbrtowc_valid_utf8(std::string_view text) noexcept {
    constexpr std::size_t invalid = std::numeric_limits<std::size_t>::max();
    constexpr std::size_t incomplete = invalid - 1;
    std::mbstate_t state{};
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '\0') {
            ++i;
            continue;
        }
        wchar_t wc = 0;
        const std::size_t consumed = std::mbrtowc(&wc, text.data() + i, text.size() - i, &state);
        if (consumed == invalid || consumed == incomplete || consumed == 0) {
            return false;
        }
        i += consumed;
    }
    return true;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const bool kUtf8Locale =
        std::setlocale(LC_CTYPE, "C.UTF-8") != nullptr;  // NOLINT(concurrency-mt-unsafe)

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer gives uint8_t*
    const std::string_view text{reinterpret_cast<const char*>(data), size};
    const bool got = nordend::core::valid_utf8(text);
    const bool got_span = nordend::core::valid_utf8(std::span<const std::uint8_t>{data, size});
    require(got == got_span);
    require(got == reference_valid_utf8(text));
    if (kUtf8Locale) {
        require(got == mbrtowc_valid_utf8(text));
    }

    // Prepending 1..7 ASCII bytes exercises every 8-byte fast-path alignment without changing
    // validity.
    constexpr std::size_t max_pad = 7;
    constexpr std::size_t max_padded_input = 256;
    if (size <= max_padded_input) {
        std::array<std::uint8_t, max_pad + max_padded_input> padded{};
        padded.fill(static_cast<std::uint8_t>('a'));
        if (size > 0) {
            std::memcpy(padded.data() + max_pad, data, size);
        }
        for (std::size_t pad = 1; pad <= max_pad; ++pad) {
            const std::span<const std::uint8_t> view{padded.data() + (max_pad - pad), size + pad};
            require(nordend::core::valid_utf8(view) == got);
        }
    }
    return 0;
}
