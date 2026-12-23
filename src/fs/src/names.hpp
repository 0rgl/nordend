#pragma once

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
#include <utility>
#include <vector>

#include "nordend/fs/operations.hpp"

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

// Items of one folder, below the request's ("" for that folder itself).
struct ItemsIn {
    std::string folder;
    std::vector<std::string> names;
};

struct Picked {
    std::vector<ItemsIn> folders;
    std::vector<std::string> errors;  // what cannot be taken along, and why
};

// The items named ("x.jpg", "Trip/x.jpg") by their folders, which must be real ones on one disk.
// An item inside another named one goes with it and is left out, unless that one is in the folder
// called stays.
Picked by_folder(const std::filesystem::path& source, const std::vector<std::string>& names,
                 const std::optional<std::string>& stays = std::nullopt);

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

}  // namespace nordend::fs
