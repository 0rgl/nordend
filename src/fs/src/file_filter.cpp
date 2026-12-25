#include "nordend/fs/file_filter.hpp"

#include <algorithm>
#include <cctype>
#include <fnmatch.h>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/fs/operations.hpp"

namespace nordend::fs {
namespace {

bool ascii_iequal_char(char a, char b) {
    return std::tolower(static_cast<unsigned char>(a)) ==
           std::tolower(static_cast<unsigned char>(b));
}

bool ascii_iequal(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, ascii_iequal_char);
}

bool ends_with_icase(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           ascii_iequal(text.substr(text.size() - suffix.size()), suffix);
}

bool is_catch_all(const FileFilter& filter) {
    return std::ranges::any_of(
               filter.globs,
               [](const std::string& glob) { return glob == "*" || glob == "*.*"; }) ||
           std::ranges::any_of(filter.types, [](const std::string& type) {
               return type == "*" || type == "*/*" || type.ends_with("/*");
           });
}

// Preferred extension for one MIME type: highest weight in globs2, breaking ties by preferring
// the extension matching the subtype (or subtype without "x-"). Adapted from noctalia-dev/luciole.
std::string primary_mime_extension(std::string_view mime_type, const MimeDatabase& mime) {
    const MimeId id = mime.find(mime_type);
    if (id == kUnknownMime) {
        return {};
    }
    const std::vector<MimeDatabase::Extension> entries = mime.extensions(id);
    if (entries.empty()) {
        return {};
    }
    const int max_weight = std::ranges::max(entries, {}, &MimeDatabase::Extension::weight).weight;
    const std::string_view canonical = mime.name(id);
    const std::size_t slash = canonical.find('/');
    const std::string_view subtype =
        slash != std::string_view::npos ? canonical.substr(slash + 1) : std::string_view{};
    const std::string_view stripped = subtype.starts_with("x-") || subtype.starts_with("X-")
                                          ? subtype.substr(2)
                                          : std::string_view{};
    const std::string* fallback = nullptr;
    for (const MimeDatabase::Extension& entry : entries) {
        if (entry.weight != max_weight) {
            continue;
        }
        if (fallback == nullptr) {
            fallback = &entry.text;
        }
        const std::string_view ext_name = std::string_view{entry.text}.substr(1);
        if (ascii_iequal(ext_name, subtype) ||
            (!stripped.empty() && ascii_iequal(ext_name, stripped))) {
            return entry.text;
        }
    }
    return fallback != nullptr ? *fallback : std::string{};
}

// The type a chooser knows a file by: from its name, without reading it.
MimeId type_by_name(const Entry& entry, const MimeDatabase& database) {
    if (entry.mime == MimeDatabase::kZeroSize) {
        return database.to_open(entry.mime, entry.file_name());
    }
    if (entry.mime != kUnknownMime) {
        return entry.mime;
    }
    if (entry.name_guess != kUnknownMime) {
        return entry.name_guess;
    }
    return MimeDatabase::kOctetStream;
}

// mime or one of its ancestors (subclasses file) named media...: "image/x-olympus-orf" is an
// image even if it only says so through a parent. At most 64 types looked at: a loop in a
// broken subclasses file ends there.
bool in_media(const MimeDatabase& database, MimeId mime, std::string_view media) {
    std::vector<MimeId> waiting{mime};
    for (std::size_t looked = 0; !waiting.empty() && looked < 64; ++looked) {
        const MimeId next = waiting.back();
        waiting.pop_back();
        if (database.name(next).starts_with(media)) {
            return true;
        }
        const std::span<const MimeId> parents = database.parents(next);
        waiting.insert(waiting.end(), parents.begin(), parents.end());
    }
    return false;
}

}  // namespace

FileFilterMatch::FileFilterMatch(const FileFilter& filter, std::shared_ptr<const MimeDatabase> mime)
    : globs_{filter.globs}, mime_{std::move(mime)} {
    for (const std::string& type : filter.types) {
        if (type == "*" || type == "*/*") {
            globs_.emplace_back("*");
        } else if (type.ends_with("/*")) {
            media_.push_back(type.substr(0, type.size() - 1));
        } else if (mime_) {
            if (const MimeId id = mime_->find(type); id != kUnknownMime) {
                types_.push_back(id);
            }
        }
    }
}

bool FileFilterMatch::passes(const Entry& entry) const {
    if (std::ranges::any_of(globs_, [&entry](const std::string& glob) {
            return fnmatch(glob.c_str(), entry.name.c_str(), FNM_CASEFOLD) == 0;
        })) {
        return true;
    }
    if (!mime_ || (types_.empty() && media_.empty())) {
        return false;
    }
    const MimeId mime = type_by_name(entry, *mime_);
    return std::ranges::any_of(types_, [&](MimeId type) { return mime_->is_a(mime, type); }) ||
           std::ranges::any_of(
               media_, [&](const std::string& media) { return in_media(*mime_, mime, media); });
}

std::string glob_extension(std::string_view pattern) {
    if (!pattern.starts_with("*.") || pattern.size() < 3) {
        return {};
    }
    std::string ext = ".";
    for (std::size_t i = 2; i < pattern.size(); ++i) {
        const char ch = pattern[i];
        if (ch == '[') {
            if (i + 3 < pattern.size() && pattern[i + 3] == ']') {
                const auto first = static_cast<unsigned char>(pattern[i + 1]);
                const auto second = static_cast<unsigned char>(pattern[i + 2]);
                if (std::isalpha(first) != 0 && std::tolower(first) == std::tolower(second)) {
                    ext.push_back(static_cast<char>(std::tolower(first)));
                    i += 3;
                    continue;
                }
            }
            return {};
        }
        if (ch == '*' || ch == '?' || ch == ']' || ch == '/' || ch == '\\') {
            return {};
        }
        if (ch == '.' && ext.back() == '.') {
            return {};
        }
        ext.push_back(ch);
    }
    if (ext.size() <= 1 || ext.back() == '.') {
        return {};
    }
    return ext;
}

std::string primary_extension(const FileFilter& filter, const MimeDatabase* mime) {
    if (is_catch_all(filter)) {
        return {};
    }
    for (const std::string& glob : filter.globs) {
        if (std::string ext = glob_extension(glob); !ext.empty()) {
            return ext;
        }
    }
    if (mime != nullptr) {
        for (const std::string& type : filter.types) {
            if (std::string ext = primary_mime_extension(type, *mime); !ext.empty()) {
                return ext;
            }
        }
    }
    return {};
}

std::size_t matched_extension_length(const FileFilter& filter, std::string_view name,
                                     const MimeDatabase* mime) {
    if (is_catch_all(filter)) {
        return 0;
    }
    std::size_t best = 0;
    for (const std::string& glob : filter.globs) {
        const std::string ext = glob_extension(glob);
        if (!ext.empty() && name.size() > ext.size() && ends_with_icase(name, ext)) {
            best = std::max(best, ext.size());
        }
    }
    if (mime != nullptr) {
        for (const std::string& type : filter.types) {
            if (type == "*" || type == "*/*" || type.ends_with("/*")) {
                continue;
            }
            const MimeId id = mime->find(type);
            if (id == kUnknownMime) {
                continue;
            }
            for (const MimeDatabase::Extension& entry : mime->extensions(id)) {
                if (name.size() > entry.text.size() && ends_with_icase(name, entry.text)) {
                    best = std::max(best, entry.text.size());
                }
            }
        }
    }
    return best;
}

std::size_t known_extension_length(std::string_view name, const MimeDatabase* mime) {
    const std::size_t last_dot = name.rfind('.');
    if (last_dot == std::string_view::npos || last_dot == 0 || last_dot + 1 >= name.size()) {
        return 0;
    }
    // Nordend's compound archive extensions (".tar.gz", ".tar.xz", ...) count as one extension
    // even when mime is null.
    const std::size_t start = extension_start(name);
    if (start > 0 && start < last_dot) {
        return name.size() - start;
    }
    if (mime == nullptr) {
        return 0;
    }
    if (const std::size_t prev_dot = name.rfind('.', last_dot - 1);
        prev_dot != std::string_view::npos && prev_dot > 0) {
        const std::string_view compound = name.substr(prev_dot);
        if (mime->has_known_extension(compound)) {
            return compound.size();
        }
    }
    const std::string_view suffix = name.substr(last_dot);
    return mime->has_known_extension(suffix) ? suffix.size() : 0;
}

}  // namespace nordend::fs
