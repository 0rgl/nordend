#include "nordend/views/type_ahead.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "nordend/core/utf8.hpp"
#include "nordend/ui/text_field.hpp"

namespace nordend::views {
namespace {

// The longest name a file system allows (NAME_MAX): more typed cannot match.
constexpr std::size_t kMaxText = 255;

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
        wanted += core::fold_codepoint(core::next_utf8_codepoint(typed, at));
    }
    const auto starts = [&wanted](const fs::Entry& entry) {
        const std::string_view name = entry.file_name();
        std::size_t at = 0;
        for (const char32_t code : wanted) {
            if (at == name.size() ||
                core::fold_codepoint(core::next_utf8_codepoint(name, at)) != code) {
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
