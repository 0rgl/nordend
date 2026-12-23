#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "nordend/fs/mime.hpp"

namespace nordend::fs {

enum class EntryKind : std::uint8_t { file, directory, other, unknown };

// One directory entry, as the views need it. A symbolic link takes the kind of its target
// (a link to a directory is a directory) and keeps is_link; a dangling link is kind other.
struct Entry {
    std::string name;  // bytes as on disk: usually UTF-8, not guaranteed
    EntryKind kind{EntryKind::unknown};
    bool is_link{false};
    // Hidden even without a leading dot (root-owned lost+found at a mount root). Kept next to
    // is_link so it fits in the existing padding instead of adding 8 bytes at the end.
    bool is_hidden{false};
    std::uint16_t mode{0};        // permission bits (07777); for a link, its target's
    std::uint64_t size{0};        // bytes; for a link, its target's
    std::int64_t modified_ns{0};  // mtime, nanoseconds since the epoch
    // Set by the loader when the kind or the name alone decides it (no file read); otherwise
    // kUnknownMime, and MimeDatabase::detect() looks at the content when the type is needed.
    MimeId mime{kUnknownMime};
    // When the name gives several types (shared-mime-info 2.5 also gives *.md to Sega ROMs), the
    // one of highest weight: sorting by type uses it, so the entry sorts with its likely kind
    // whether or not its content has been sniffed. kUnknownMime otherwise.
    MimeId name_guess{kUnknownMime};
    // make_sort_key(name), made where the entry is read; made again when the name changes. Empty:
    // made at each comparison instead.
    std::string sort_key{};  // NOLINT(readability-redundant-member-init): GCC wants one

    [[nodiscard]] bool hidden() const noexcept {
        return is_hidden || (!name.empty() && name.front() == '.');
    }

    // The name to show: in search results (search.hpp) name is a path below the searched folder.
    [[nodiscard]] std::string_view file_name() const noexcept {
        return std::string_view{name}.substr(name.rfind('/') + 1);
    }

    // "Trip" for "Trip/P1.ORF", "" outside search results.
    [[nodiscard]] std::string_view folder() const noexcept {
        const std::size_t slash = name.rfind('/');
        return std::string_view{name}.substr(0, slash == std::string::npos ? 0 : slash);
    }

    [[nodiscard]] bool is_directory() const noexcept { return kind == EntryKind::directory; }
};

#if defined(__x86_64__) && defined(__GLIBC__) && defined(__GLIBCXX__) && _GLIBCXX_USE_CXX11_ABI
static_assert(sizeof(Entry) == 96);
#endif

}  // namespace nordend::fs
