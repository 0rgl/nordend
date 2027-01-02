#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/fs/operations.hpp"
#include "nordend/fs/transfer.hpp"

namespace nordend::fs {

// "photo.ORF" -> {"photo", ".ORF"}, "backup.tar.gz" -> {"backup", ".tar.gz"} (extension_start);
// no dot (or only a leading one) -> {name, ""}.
inline std::pair<std::string_view, std::string_view> split_extension(std::string_view name) {
    const std::size_t start = extension_start(name);
    return {name.substr(0, start), name.substr(start)};
}

// At the last dot alone, as darktable names a photo's sidecars: "a.tar.gz" -> {"a.tar", ".gz"}.
// Folders do not count: "x.y/a.jpg" -> {"x.y/a", ".jpg"}.
inline std::pair<std::string_view, std::string_view> split_last_extension(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot <= name.rfind('/') + 1) {
        return {name, {}};
    }
    return {name.substr(0, dot), name.substr(dot)};
}

// A hidden name an entry takes on its way to another one: ".nordend-rename-1a2b3c4d".
inline std::string hidden_name(std::random_device& random) {
    return std::format(".nordend-rename-{:08x}", random());
}

// text in one case, by Unicode's simple case folding (PCRE2): equal for names FAT takes as one.
std::string folded(std::string_view text);

// a and b are one name in another case ("a.JPG", "a.jpg"; "Ärger", "ärger"), by Unicode's case
// folding (PCRE2). A trailing dot or space, which FAT also ignores, is another name.
bool only_case_differs(std::string_view a, std::string_view b);

// The mount path is on, links followed: its mount ID, or its device where the kernel gives none.
std::optional<std::uint64_t> mount_of(const std::filesystem::path& path, std::error_code& error);

// Opens folder, reached from root by real folders of its disk alone; an empty root allows any
// folder. -1 and error when it cannot be.
int open_below(const std::filesystem::path& root, const std::filesystem::path& folder,
               std::error_code& error);

// The folder open at (O_PATH will do), opened again to be listed; -1 and errno when it cannot be.
int open_to_read(int at);

// The names in the folder open at (O_PATH will do), those read before an error too.
std::vector<std::string> names_at(int at, std::error_code& error);
std::vector<std::string> names_in(const std::filesystem::path& directory, std::error_code& error);

// A listing that failed leaves an item's sidecars unknown: the item is not touched. Not so in a
// folder that may be entered but not read, which never tells them.
inline bool sidecars_unknown(const std::error_code& unread) {
    return unread && unread != std::errc::permission_denied;
}

// Tells a file that is gone for good from one whose disk is not mounted now: its folder is there,
// and not in place of a mount that fstab has (missing_mount()). Each folder is looked at once.
class Gone {
public:
    explicit Gone(std::filesystem::path fstab) : fstab_{std::move(fstab)} {}

    bool operator()(const std::filesystem::path& path);

private:
    std::filesystem::path fstab_;
    std::unordered_map<std::string, bool> folders_;
};

// TransferRequest::strangers, to look them up.
std::unordered_set<std::string> strangers_of(const TransferRequest& request);

// The photos whose darktable sidecar a file called xmp would be, folded: "a_01.jpg.xmp" is
// "a_01.jpg"'s or, as a duplicate's, "a.jpg"'s. None for any other name.
std::vector<std::string> photos_of(std::string_view xmp);

// Items of one folder, below the request's ("" for that folder itself).
struct ItemsIn {
    std::string folder;
    std::vector<std::string> names;
};

struct Picked {
    std::vector<ItemsIn> folders;
    std::vector<std::string> errors;       // what cannot be taken along, and why
    std::vector<std::string> stat_failed;  // paths rejected by stat() on their folder
    std::optional<dev_t> disk;             // the folders'
};

// The items named ("x.jpg", "Trip/x.jpg") by their folders, which must be real ones on one disk.
// An item inside another named one goes with it and is left out, unless that one is in the folder
// called stays.
Picked by_folder(const std::filesystem::path& source, const std::vector<std::string>& names,
                 const std::optional<std::string>& stays = std::nullopt);

// The folders of a request's items, each opened when needed and through real folders only: a link
// put in the place of one that by_folder() passed is not followed.
class OpenFolders {
public:
    // disk: the one the folders below source must be on; none allows any.
    OpenFolders(const std::filesystem::path& source, std::optional<dev_t> disk);
    // The same with source open already; closed here.
    OpenFolders(int source, std::optional<dev_t> disk);
    ~OpenFolders();
    OpenFolders(const OpenFolders&) = delete;
    OpenFolders& operator=(const OpenFolders&) = delete;
    OpenFolders(OpenFolders&&) = delete;
    OpenFolders& operator=(OpenFolders&&) = delete;

    // A descriptor (O_PATH) of folder, "" for source itself, valid until the next call. -1 and
    // error when it cannot be opened.
    int at(const std::string& folder, std::error_code& error);

    // The same for a folder below source, on any thread; the caller closes it.
    [[nodiscard]] int open(const std::string& folder, std::error_code& error) const;

private:
    int source_;
    std::error_code unopened_;  // why there is no source_
    std::optional<dev_t> disk_;
    std::string name_;
    int last_{-1};
};

// statfs f_type of the kernel's two NTFS drivers, not in linux/magic.h.
inline constexpr std::uint64_t kNtfsMagic = 0x5346544eULL;
inline constexpr std::uint64_t kNtfs3Magic = 0x7366746eULL;

// A file system whose names follow Windows' rules. fuseblk is ntfs-3g or exfat-fuse.
bool windows_names(std::string_view mount_type);

// name with "_" for what those refuse: "02:11" -> "02_11", "Wait." -> "Wait_".
std::string fitting(std::string name);

using NewNames = std::unordered_map<std::string, std::string>;

// The names that change on such a disk, and their new ones: "a:b" next to "a_b" becomes "a_b 2".
// names are those going there, others the rest of the folder.
NewNames fitting_names(std::vector<std::string> names, std::vector<std::string> others,
                       const std::function<bool(const std::string& name)>& is_folder);

// from and to find the same file: two hard links, or one entry spelled otherwise where case does
// not count (FAT, exFAT, casefold), which only the folder's listing tells apart.
inline bool same_file(int dir, const char* from, const char* to) {
    struct stat a{};
    struct stat b{};
    return fstatat(dir, from, &a, AT_SYMLINK_NOFOLLOW) == 0 &&
           fstatat(dir, to, &b, AT_SYMLINK_NOFOLLOW) == 0 && a.st_dev == b.st_dev &&
           a.st_ino == b.st_ino;
}

// True when renameat2(..., RENAME_NOREPLACE) failed because the file system does not support it.
[[nodiscard]] inline bool no_rename_noreplace(int code) noexcept {
    return code == EINVAL || code == ENOSYS || code == EOPNOTSUPP;
}

// Follows link's target chain, a relative first step from base_dir; true if any step is the entry
// target_name inside target_folder, or target_entry under another spelling (a case-insensitive
// disk). False when link is not a symlink.
[[nodiscard]] bool link_leads_to(const std::filesystem::path& link,
                                 const std::filesystem::path& base_dir,
                                 const struct stat& target_folder, std::string_view target_name,
                                 const struct stat* target_entry);

struct VerifiedWrite {
    std::error_code error;
    std::string problem;  // empty when verified; ready to show after "{name}: "
    bool kept{false};     // true when the file was left in place at the destination
};

// Checks a file placed on a takes_copies_only() mount after rename: must be a regular file
// matching written bytes. Size 0 for a non-empty write leaves the file in place and reports it as
// unverifiable; any other size mismatch removes the file.
[[nodiscard]] VerifiedWrite verify_written_file(int dir, const char* name, std::uint64_t written);

// True when folder resolves to the mount root of fuse.gvfsd-fuse or fuse.kio-fuse, where direct
// children may name phone or camera backends while the root itself is not one.
[[nodiscard]] bool is_phone_mount_root(std::string_view mountinfo,
                                       const std::filesystem::path& folder);

}  // namespace nordend::fs
