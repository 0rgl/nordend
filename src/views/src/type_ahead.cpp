#include "nordend/views/type_ahead.hpp"

#include <array>
#include <clocale>
#include <cstddef>
#include <cwctype>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "nordend/ui/text_field.hpp"

namespace nordend::views {
namespace {

// The longest name a file system allows (NAME_MAX): more typed cannot match.
constexpr std::size_t kMaxText = 255;

// The least character a sequence of 1, 2, 3 or 4 bytes may hold: below it, an overlong one.
constexpr std::array<char32_t, 4> kLeast{0, 0x80U, 0x800U, 0x10000U};

// The character at text[at]; at moves past it. A byte that starts no valid UTF-8 is a value of
// its own, past Unicode, so it matches only itself.
char32_t next_code(std::string_view text, std::size_t& at) {
    const auto lead = static_cast<unsigned char>(text[at++]);
    if (lead < 0x80U) {
        return lead;
    }
    const char32_t invalid = 0x110000U + lead;
    if (lead < 0xC2U || lead > 0xF4U) {
        return invalid;  // a continuation byte, an overlong lead, or past U+10FFFF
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
    if (code < kLeast.at(more) || code > 0x10FFFFU || (code >= 0xD800U && code <= 0xDFFFU)) {
        return invalid;  // overlong, past Unicode, or a surrogate
    }
    at += more;
    return code;
}

// Nordend keeps the C locale, whose case mapping stops at ASCII; C.UTF-8 has all of Unicode's.
char32_t lower(char32_t code) {
    if (code < 0x80U) {
        return code >= 'A' && code <= 'Z' ? code + ('a' - 'A') : code;
    }
    static const locale_t kUtf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    const auto wide = static_cast<wint_t>(code);
    return static_cast<char32_t>(kUtf8 != nullptr ? towlower_l(wide, kUtf8) : towlower(wide));
}

}  // namespace

bool TypeAhead::type(const std::filesystem::path& folder, std::string_view text,
                     Clock::time_point now) {
    if (!ui::typable(text)) {
        return false;
    }
    erasing_ = false;
    if (!active(folder, now)) {
        text_.clear();
        folder_ = folder;
    }
    if (text_.size() + text.size() <= kMaxText) {
        text_ += text;
    }
    last_ = now;
    return true;
}

bool TypeAhead::erase(const std::filesystem::path& folder, Clock::time_point now, bool repeat) {
    if (!(repeat && erasing_)) {
        erasing_ = active(folder, now);
        if (!erasing_) {
            return false;
        }
    }
    if (!text_.empty()) {
        std::size_t at = text_.size() - 1;
        while (at > 0 && (static_cast<unsigned char>(text_[at]) & 0xC0U) == 0x80U) {
            --at;
        }
        text_.erase(at);
    }
    last_ = now;
    return true;
}

bool TypeAhead::active(const std::filesystem::path& folder, Clock::time_point now) const {
    return !text_.empty() && now - last_ < kPause && folder == folder_;
}

std::optional<std::size_t> first_starting(std::span<const fs::Entry> entries,
                                          std::string_view typed) {
    if (typed.empty()) {
        return std::nullopt;
    }
    std::u32string wanted;
    for (std::size_t at = 0; at < typed.size();) {
        wanted += lower(next_code(typed, at));
    }
    const auto starts = [&wanted](const fs::Entry& entry) {
        const std::string_view name = entry.file_name();
        std::size_t at = 0;
        for (const char32_t code : wanted) {
            if (at == name.size() || lower(next_code(name, at)) != code) {
                return false;
            }
        }
        return true;
    };
    const auto found = std::ranges::find_if(entries, starts);
    if (found == entries.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(found - entries.begin());
}

}  // namespace nordend::views
