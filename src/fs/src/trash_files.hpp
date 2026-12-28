#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "nordend/fs/trash.hpp"

// How a trash's files/ and info/ are written, for run_trash and for what a transfer replaces.
namespace nordend::fs {

inline constexpr std::string_view kInfoSuffix = ".trashinfo";

// rename(2) that never replaces (with a check first where the file system lacks it); from is in
// the folder open at, or a path of its own.
std::error_code rename_new_at(int at, const std::filesystem::path& from,
                              const std::filesystem::path& to);

// home with its files/ and info/, made when missing.
std::expected<TrashDir, std::error_code> ready_home_trash(const std::filesystem::path& home);

// What relative paths in a trash's .trashinfo files start from: the top directory, or for the
// home trash the folder it is in ($XDG_DATA_HOME).
std::filesystem::path relative_base(const std::filesystem::path& trash);

// What the .trashinfo of item, in a trash's files/, says; nullopt when there is none to read.
std::optional<TrashInfo> info_of(const std::filesystem::path& item);

// A name in a trash whose .trashinfo is written, complete, before anything goes there.
struct TrashSlot {
    std::filesystem::path item;  // in files/: free, unless a file lies there without its info
    std::filesystem::path info;
};

// The first free name for original, tried from trash_name(id) on; id is left at the one taken.
std::expected<TrashSlot, std::error_code> take_slot(const TrashDir& trash,
                                                    const std::filesystem::path& original, int& id);

// The deletion date in a .trashinfo becomes now: another file is about to take the item's place,
// and what empties a trash by age must not take it for an old one. Left as it is on a full disk.
void renew_deletion_date(const std::filesystem::path& info);

}  // namespace nordend::fs
