#include "nordend/views/fuzzy.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fzy/src/match.h"  // NOLINT(misc-include-cleaner): has_match, match, match_positions
#include "nordend/core/utf8.hpp"

namespace nordend::views {
namespace {

// fzy gives +infinity to a whole-text match and -infinity when it cannot tell: kept finite so
// they still sort (and add up over the terms).
double finite(double score) {
    if (std::isinf(score)) {
        return score > 0.0 ? 1e9 : -1e9;
    }
    return score;
}

// The last part of a relative path, and where it starts.
std::size_t name_start(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? 0 : slash + 1;
}

}  // namespace

bool better_rank(const PathRank& a, const PathRank& b) noexcept {
    if (a.tier != b.tier) {
        return a.tier < b.tier;
    }
    if (a.depth != b.depth) {
        return a.depth < b.depth;
    }
    return a.score > b.score;
}

FuzzyQuery::FuzzyQuery(std::string_view query) {
    // fzy widens only lowercase ASCII query characters: fold both query and non-ASCII text through
    // the shared UTF-8 case folder so accented letters match regardless of case.
    const auto add = [this](const std::string& raw) {
        if (raw.empty()) {
            return;
        }
        std::string pattern;
        // Any term with '*' or '?' becomes a glob (brackets handled too); "[2024]" alone
        // stays fuzzy so literal bracketed names still match as typed.
        if (raw.find_first_of("*?") != std::string::npos) {
            pattern = raw;
            has_globs_ = true;
        }
        terms_.push_back({.text = core::fold_utf8(raw), .pattern = std::move(pattern)});
    };
    std::string raw;
    for (const char c : query) {
        if (c == ' ' || c == '\0') {
            add(raw);
            raw.clear();
        } else {
            raw += c;
        }
    }
    add(raw);
}

bool FuzzyQuery::prepare(const std::string& term, std::string_view text) {
    if (text.size() > kFuzzyMaxLength || text.contains('\0')) {
        return false;
    }
    if (core::is_ascii(text)) {
        if (term.size() > text.size()) {
            return false;
        }
        haystack_.assign(text);
    } else {
        core::fold_utf8_into(text, haystack_);
        if (term.size() > haystack_.size() || haystack_.size() > kFuzzyMaxLength) {
            return false;
        }
    }
    return has_match(term.c_str(), haystack_.c_str()) != 0;
}

bool FuzzyQuery::match_globs(std::string_view name) {
    if (!has_globs_) {
        return true;
    }
    if (name.contains('\0')) {
        return false;
    }
    return std::ranges::all_of(terms_, [name](const Term& term) {
        return term.pattern.empty() || core::glob_match_utf8(term.pattern, name);
    });
}

std::optional<double> FuzzyQuery::term_score(const std::string& term, std::string_view text) {
    if (!prepare(term, text)) {
        return std::nullopt;
    }
    return finite(match(term.c_str(), haystack_.c_str()));
}

std::vector<std::size_t> FuzzyQuery::term_positions(const std::string& term,
                                                    std::string_view text) {
    if (text.size() > kFuzzyMaxLength || text.contains('\0')) {
        return {};
    }
    if (core::is_ascii(text)) {
        if (term.size() > text.size()) {
            return {};
        }
        haystack_.assign(text);
        if (has_match(term.c_str(), haystack_.c_str()) == 0) {
            return {};
        }
        std::vector<std::size_t> out(term.size());
        match_positions(term.c_str(), haystack_.c_str(), out.data());
        return out;
    }
    // Fold text while recording each folded byte's source character span in original text.
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    haystack_.clear();
    haystack_.reserve(text.size());
    spans.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const std::size_t before = haystack_.size();
        const char32_t code = core::next_utf8_codepoint(text, at);
        if (code < 0x80U) {
            const auto c = static_cast<char>(code);
            haystack_.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c);
        } else if (code > 0x10FFFFU) {
            haystack_.push_back(text[start]);
        } else {
            core::append_utf8_codepoint(haystack_, core::fold_codepoint(code));
        }
        for (std::size_t i = before; i < haystack_.size(); ++i) {
            spans.emplace_back(start, at);
        }
    }
    if (term.size() > haystack_.size() || haystack_.size() > kFuzzyMaxLength ||
        has_match(term.c_str(), haystack_.c_str()) == 0) {
        return {};
    }
    std::vector<std::size_t> folded_pos(term.size());
    match_positions(term.c_str(), haystack_.c_str(), folded_pos.data());
    std::vector<std::size_t> out;
    out.reserve(folded_pos.size());
    for (const std::size_t pos : folded_pos) {
        const auto [start, end] = spans[pos];
        for (std::size_t b = start; b < end; ++b) {
            out.push_back(b);
        }
    }
    std::ranges::sort(out);
    const auto [first, last] = std::ranges::unique(out);
    out.erase(first, last);
    return out;
}

std::optional<double> FuzzyQuery::score(std::string_view text) {
    double total = 0.0;
    for (const Term& term : terms_) {
        const std::optional<double> found = term_score(term.text, text);
        if (!found) {
            return std::nullopt;
        }
        total += *found;
    }
    return total;
}

std::vector<std::size_t> FuzzyQuery::positions(std::string_view text) {
    std::vector<std::size_t> all;
    for (const Term& term : terms_) {
        const std::vector<std::size_t> found = term_positions(term.text, text);
        if (found.empty()) {
            return {};
        }
        all.insert(all.end(), found.begin(), found.end());
    }
    std::ranges::sort(all);
    const auto [first, last] = std::ranges::unique(all);
    all.erase(first, last);
    return all;
}

std::optional<PathRank> FuzzyQuery::path_rank(std::string_view path) {
    const std::string_view name = path.substr(name_start(path));
    if (!match_globs(name)) {
        return std::nullopt;
    }
    PathRank rank;
    bool lowered = false;
    for (const Term& term : terms_) {
        if (!term.pattern.empty()) {
            continue;
        }
        PathRank::Tier tier = PathRank::Tier::folders;
        std::optional<double> found = term_score(term.text, name);
        if (found) {
            if (!lowered) {
                core::fold_utf8_into(name, lower_);
                lowered = true;
            }
            if (lower_ == term.text) {
                tier = PathRank::Tier::equal;
            } else if (lower_.starts_with(term.text)) {
                tier = PathRank::Tier::prefix;
            } else if (lower_.contains(term.text)) {
                tier = PathRank::Tier::contains;
            } else {
                tier = PathRank::Tier::scattered;
            }
        } else {
            found = term_score(term.text, path);
            if (!found) {
                return std::nullopt;
            }
        }
        rank.tier = std::max(rank.tier, tier);
        rank.score += *found;
    }
    rank.depth = static_cast<std::size_t>(std::ranges::count(path, '/'));
    return rank;
}

std::vector<std::size_t> FuzzyQuery::path_positions(std::string_view path) {
    const std::size_t start = name_start(path);
    const std::string_view name = path.substr(start);
    if (!match_globs(name)) {
        return {};
    }
    std::vector<std::size_t> all;
    for (const Term& term : terms_) {
        if (!term.pattern.empty()) {
            continue;
        }
        std::vector<std::size_t> found = term_positions(term.text, name);
        if (found.empty()) {
            found = term_positions(term.text, path);
            if (found.empty()) {
                return {};
            }
        } else {
            for (std::size_t& at : found) {
                at += start;
            }
        }
        all.insert(all.end(), found.begin(), found.end());
    }
    std::ranges::sort(all);
    const auto [first, last] = std::ranges::unique(all);
    all.erase(first, last);
    return all;
}

std::optional<double> fuzzy_score(std::string_view query, std::string_view text) {
    return FuzzyQuery{query}.score(text);
}

std::vector<std::size_t> fuzzy_positions(std::string_view query, std::string_view text) {
    return FuzzyQuery{query}.positions(text);
}

}  // namespace nordend::views
