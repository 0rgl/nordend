#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "trash_files.hpp"

namespace nordend::fs {

// The file at path (a link itself, not what it leads to); inode 0 when there is none.
[[nodiscard]] FileId id_of(const std::filesystem::path& path);

// Whether path is still the file id says; false when id says none.
[[nodiscard]] bool is_still(const std::filesystem::path& path, const FileId& id);

// What became of a replaced file.
enum class InTrash : std::uint8_t {
    here,
    gone,     // emptied, restored, or another file has its name there
    no_disk,  // neither the trash nor the file in its place is there: an unmounted disk
};

[[nodiscard]] InTrash find_replaced(const KeptFile& file);

// "P1.ORF: the disk it was on is not there".
[[nodiscard]] std::string no_disk_text(const KeptFile& file);

// Takes file.trashed out of the trash to place, over what is there or (over false) never replacing.
[[nodiscard]] std::error_code take_back(const KeptFile& file, const std::filesystem::path& place,
                                        bool over);

// Two entries of one file system trade places in one step.
[[nodiscard]] std::error_code exchange(const std::filesystem::path& one,
                                       const std::filesystem::path& other);

// True when exchange() failed because the file system does not support it.
[[nodiscard]] bool no_exchange(const std::error_code& error);

// A photo and its sidecars, or a file alone, placed together: into result.kept.
void add_kept(TransferResult& result, std::vector<KeptFile>& files);

// Puts files in the place of others, which go to the trash of their disk. Any thread.
//
// The new file is renamed into the trash first, under the .trashinfo written for the old one, then
// the two trade places: the old name is never missing, and whatever stops it, both files are on
// the disk. Where they cannot trade (exFAT, NTFS), the old one goes to the trash and the new one
// takes its name.
class ReplacedFiles {
public:
    // home: the home trash; empty keeps nothing. top: TransferRequest::trash_top.
    // mount_table: TransferRequest::mount_table.
    ReplacedFiles(std::filesystem::path home, std::filesystem::path top,
                  std::filesystem::path mount_table);

    // Whether a file replaced in folder can go to a trash: one is there, or can be made. Makes
    // nothing.
    [[nodiscard]] bool keeps(const std::filesystem::path& folder);

    // from takes the place of the file at to. KeptFile::trashed is empty when to was free by now.
    [[nodiscard]] std::expected<KeptFile, std::error_code> put(const std::filesystem::path& from,
                                                               const std::filesystem::path& to);

    // The file trashed (in a trash's files/) takes its place back, and the one there goes to the
    // trash: where it is now, empty when place was free.
    [[nodiscard]] std::expected<std::filesystem::path, std::error_code> swap(
        const std::filesystem::path& trashed, const std::filesystem::path& place);

    // The file at place goes to the trash alone: where it is now.
    [[nodiscard]] std::expected<std::filesystem::path, std::error_code> trash(
        const std::filesystem::path& place);

private:
    struct Disk {
        std::filesystem::path trash;  // the home trash, or the disk's top; empty: keeps nothing
        bool home{false};
        std::optional<TrashDir> ready{};  // NOLINT(readability-redundant-member-init)
        bool in_two_steps{false};         // it cannot exchange
    };

    Disk& disk_of(const std::filesystem::path& folder);  // mutex_ held
    [[nodiscard]] Disk look_at(const std::filesystem::path& folder, std::uint64_t mount) const;
    std::expected<TrashDir, std::error_code> ready_trash(const std::filesystem::path& folder,
                                                         bool& in_two_steps);
    void cannot_exchange(const std::filesystem::path& folder);
    // A slot for the file at place, and what fill() puts there; tried again while a file without
    // its info lies in the slot.
    std::expected<TrashSlot, std::error_code> fill_slot(
        const TrashDir& trash, const std::filesystem::path& place,
        const std::function<std::error_code(const TrashSlot&)>& fill);

    std::filesystem::path home_;
    std::filesystem::path top_;
    std::filesystem::path mount_table_;
    std::mutex mutex_;  // what follows
    std::map<std::pair<dev_t, std::uint64_t>, Disk> disks_;
    // The last number given to a name taken before, so thousands of one name are not all tried.
    std::unordered_map<std::string, int> numbers_;
    std::pair<std::filesystem::path, std::filesystem::path> last_folder_;  // and its real path
};

}  // namespace nordend::fs
