#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nordend/core/worker_pool.hpp"

// Changes to the file system the user asks for: new folders and files, and renames. Blocking: run
// them on a worker. They never replace an existing entry.
namespace nordend::fs {

// Why name cannot name an entry ("A name cannot contain /"); nullopt when it can.
[[nodiscard]] std::optional<std::string> name_problem(std::string_view name);

// Where name's extension starts: at its last dot, or at ".tar" before a compressor's (".tar.gz",
// ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.zstd", ".tar.lz", ".tar.lz4", ".tar.lzma", ".tar.lzo",
// ".tar.lrz", ".tar.Z"),
// ASCII case aside. name.size() when it has none: no dot, or only a leading one (".bashrc").
[[nodiscard]] std::size_t extension_start(std::string_view name) noexcept;

// Whether name has the shape of a short 8.3 name: "PROGRA~1.TXT".
[[nodiscard]] bool may_be_short_name(std::string_view name) noexcept;

// Whether name in folder leads to an entry listed under another one: on FAT "PROGRA~1.TXT" is also
// "Program Notes.txt", and replacing it would replace that file.
[[nodiscard]] bool is_other_short_name(const std::filesystem::path& folder, std::string_view name);

// A default name in the user's language ("New Folder", "Archive"): english when the catalog's
// translation could not name an entry here (a /, "..", nothing), so no catalog leads elsewhere.
[[nodiscard]] std::string default_name(std::string_view translated, std::string_view english);

struct MadeFolder {
    std::string name;  // empty on error
    std::error_code error;
    // Ready to show when refused (e.g. a read-only phone mount).
    std::string problem{};  // NOLINT(readability-redundant-member-init): designated initializers
};

// Makes a folder in directory called base, else "base 2", "base 3"...: the first free name,
// taken atomically (mkdir fails on an existing one, and the next is tried).
[[nodiscard]] MadeFolder make_folder(
    const std::filesystem::path& directory, std::string_view base,
    const std::filesystem::path& mount_table = "/proc/self/mountinfo");

struct MadeFile {
    std::string name;  // empty on error
    std::error_code error;
    // Ready to show when a check after writing failed (e.g. server reported size 0).
    std::string problem{};  // NOLINT(readability-redundant-member-init): designated initializers
};

// Makes a file in directory called name, else "name 2" ("Letter 2.odt": the number goes before
// the extension), "name 3"...: the first free name, taken atomically (O_EXCL). Empty, or with
// the contents and permissions of from (a template); a copy that fails leaves nothing.
[[nodiscard]] MadeFile make_file(const std::filesystem::path& directory, std::string_view name,
                                 const std::filesystem::path& from = {},
                                 const std::filesystem::path& mount_table = "/proc/self/mountinfo");

enum class Saving : std::uint8_t { image, text };

struct SaveLimits {
    std::size_t max_bytes{64U << 20U};
    std::chrono::milliseconds time{10'000};  // for all of it: a program still sending is given up
};

enum class SaveProblem : std::uint8_t {
    none,
    empty,          // nothing came
    too_large,      // more than max_bytes
    too_slow,       // not all of it in time
    not_a_picture,  // an image whose first bytes are none of image_extension()'s
    failed,         // error says why
    not_mounted,    // the folder is where fstab mounts something that is not: why says so
    refused,        // refused before writing (e.g. a phone mount): why says so
};

struct Saved {
    std::string name;  // the new file's; empty unless problem is none
    SaveProblem problem{SaveProblem::none};
    std::error_code error;
    // not_mounted's words. NOLINTNEXTLINE(readability-redundant-member-init): GCC wants one
    std::string why{};
};

// A picture's extension from its first bytes (12 are enough): ".png", ".jpg", ".gif", ".webp",
// ".avif", ".jxl" or ".tif"; empty for anything else.
[[nodiscard]] std::string_view image_extension(std::span<const std::byte> head) noexcept;

// Saves what another program hands over (a drop) as a new file in directory: source, a
// non-blocking pipe (the caller's to close), is read to its end into a hidden file, which then
// takes the name stem and the extension (an image's from its first bytes, ".txt" for text), else
// "stem 2"..., never over anything. On any problem nothing stays behind. A cancelled token gives
// up (failed, operation_canceled).
[[nodiscard]] Saved save_stream(const std::filesystem::path& directory, int source,
                                std::string_view stem, Saving kind, const core::CancelToken& token,
                                const SaveLimits& limits = {},
                                const std::filesystem::path& mount_table = "/proc/self/mountinfo");

// The same for text already read: "stem.txt".
[[nodiscard]] Saved save_text(const std::filesystem::path& directory, std::string_view text,
                              std::string_view stem,
                              const std::filesystem::path& mount_table = "/proc/self/mountinfo");

// The templates "New File" offers: the regular files in directory (links to them too), not
// hidden nor backups ("~"), sorted by name; empty when there is no such folder.
[[nodiscard]] std::vector<std::string> templates_in(const std::filesystem::path& directory);

// The darktable sidecars of a file among names (the directory's entries), sorted: "X.ORF.xmp" and
// the duplicates "X_01.ORF.xmp" (an underscore and two or more digits before the file's
// extension), unless a file of the directory has the duplicate's name ("X_1234.ORF": the sidecar
// is its own).
[[nodiscard]] std::vector<std::string> sidecars_of(std::span<const std::string> names,
                                                   std::string_view name);

// The darktable sidecars of a directory's files, found in one pass over names (its entries), so
// that an operation on many files of a folder does not read every name again for each, as
// sidecars_of() does for one. names must outlive it.
class SidecarIndex {
public:
    explicit SidecarIndex(std::span<const std::string> names);

    // As sidecars_of(names, name).
    [[nodiscard]] std::vector<std::string> of(std::string_view name) const;

private:
    struct Hash {
        using is_transparent = void;

        std::size_t operator()(std::string_view text) const noexcept {
            return std::hash<std::string_view>{}(text);
        }
    };

    // The photo's name to its sidecars.
    std::unordered_map<std::string, std::vector<std::string_view>, Hash, std::equal_to<>> photos_;
};

// The name a sidecar of from (one sidecars_of gave) takes when from becomes to.
[[nodiscard]] std::string sidecar_name(std::string_view sidecar, std::string_view from,
                                       std::string_view to);

// The darktable sidecars that go with a file and the names they take when it is renamed to to:
// "X.ORF.xmp" becomes "Y.ORF.xmp", and duplicates "X_01.ORF.xmp" (an underscore and two or more
// digits before the file's extension) become "Y_01.ORF.xmp", unless a file of the directory has
// the duplicate's name ("X_1234.ORF": the sidecar is its own). names: the directory's entries.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> sidecar_renames(
    std::span<const std::string> names, std::string_view from, std::string_view to);
// The same through an index, for many files of one directory.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> sidecar_renames(
    const SidecarIndex& sidecars, std::string_view from, std::string_view to);

struct Renamed {
    std::error_code error;  // the entry itself could not be renamed: nothing changed, unless
                            // problem says where it was left
    // Ready to show when error is set or a sidecar could not follow: "X.ORF.xmp already exists".
    std::string problem;
    std::size_t sidecars{0};  // sidecars renamed with it
};

// Renames directory/from to directory/to without replacing anything (renameat2 with
// RENAME_NOREPLACE; on file systems without it, a check first). A regular file takes its darktable
// sidecars along; if one of their new names is taken, nothing is renamed. A change of case alone
// works where case does not count (FAT, exFAT), through a hidden name.
[[nodiscard]] Renamed rename_entry(
    const std::filesystem::path& directory, const std::string& from, const std::string& to,
    const std::filesystem::path& mount_table = "/proc/self/mountinfo");

// Moves from (in the folder from_dir) to to (in to_dir) without replacing anything: file_exists
// when to is taken. For an entry no one else uses yet, such as a finished archive or an extracted
// item. Where the file system has no RENAME_NOREPLACE (NFS, NTFS-3G, FUSE), a file or link takes
// the name through linkat, which fails on a taken name too; a folder, or a file where linkat fails
// otherwise, is checked first and then renamed.
[[nodiscard]] std::error_code place_new_at(int from_dir, const char* from, int to_dir,
                                           const char* to);

// For tests: place_new_at() on a file system without RENAME_NOREPLACE.
[[nodiscard]] std::error_code place_new_at_without_noreplace(int from_dir, const char* from,
                                                             int to_dir, const char* to);

}  // namespace nordend::fs
