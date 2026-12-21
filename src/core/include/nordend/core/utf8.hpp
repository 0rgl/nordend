#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace nordend::core {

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
