#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace nordend::core {

enum class TextFileStatus : std::uint8_t {
    ok,
    missing,
    open_error,
    not_regular,
    too_large,
    read_error,
};

struct TextFile {
    bool exists{false};  // false: no such file, which callers usually treat as "use defaults"
    std::string text;
    std::string error;  // set when the file exists but cannot be read; text is then empty
    TextFileStatus status{TextFileStatus::missing};
};

// Reads a whole regular file, opened once without waiting (a FIFO is refused, never waited on).
// A file larger than max_bytes is an error. Never throws for I/O problems: they land in error.
[[nodiscard]] TextFile read_text_file(
    const std::filesystem::path& path,
    std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

struct WriteOptions {
    unsigned mode{0644};  // a new file's permissions; one already there keeps its own
    // The program's own file (state.toml): mode and a rwx------ folder even when they are there.
    bool private_file{false};
    // A symbolic link's target is written and the link stays (a dotfiles repository's); one that
    // leads nowhere, or into a read-only place (home-manager's), is an error. False: the link is
    // replaced by a file, for a file that must never write into what a link leads to.
    bool through_links{true};
};

// folder and the folders above it, those missing made rwx------ (the XDG base directory spec).
[[nodiscard]] std::error_code make_private_folders(const std::filesystem::path& folder);

// Flushes a directory's entries (after rename or unlink) to storage. Filesystems that do not
// support directory fsync (EINVAL, EROFS, EOPNOTSUPP) return no error.
[[nodiscard]] std::error_code sync_directory(const std::filesystem::path& folder);

// Replaces path's content with text, all or nothing: written to a hidden file beside it, synced,
// renamed over it, and its directory synced. Missing folders are made rwx------, as the XDG base
// directory spec asks. Returns what failed.
[[nodiscard]] std::error_code write_file_atomically(const std::filesystem::path& path,
                                                    std::string_view text,
                                                    const WriteOptions& options = {});

// Unlinks path and syncs its parent directory. Already absent (ENOENT) is not an error.
[[nodiscard]] std::error_code remove_file_atomically(const std::filesystem::path& path);

// The file:// URI of an absolute path, escaped exactly as GLib's g_filename_to_uri does (other
// programs compare these strings: thumbnails by their MD5, bookmarks, the clipboard).
[[nodiscard]] std::string file_uri(const std::filesystem::path& absolute);

// The local path a file URI names ("file:///a%20b", "file://localhost/a", or this machine's host
// name, case-insensitively), normalized; nullopt for anything else (another host, another scheme,
// a relative path, a NUL byte).
[[nodiscard]] std::optional<std::filesystem::path> path_from_uri(std::string_view uri);

}  // namespace nordend::core
