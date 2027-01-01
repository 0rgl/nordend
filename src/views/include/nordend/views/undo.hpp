#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "nordend/fs/permissions.hpp"
#include "nordend/fs/transfer.hpp"

// What Ctrl+Z undoes (ROADMAP 6.7): the last operation on files, as it was done. Undoing one
// does its inverse, which is itself an operation: that one is what Ctrl+Shift+Z undoes again.
namespace nordend::views {

struct FileOperation {
    enum class Kind : std::uint8_t {
        rename,   // from the old names to the new (their sidecars follow)
        create,   // one item: to = the new folder or file; from = its template, or empty
        copy,     // undone by trashing the copies
        move,     // undone by moving them back
        trash,    // to = where each went in the trash's files/: undone by restoring
        restore,  // undone by trashing again
        erase,    // cannot be undone
        // Allowed to run as a program, or no longer (items: from = to = each file; modes: its
        // bits before and after): undone by giving the bits before back
        permissions,
    };

    Kind kind{Kind::copy};
    std::vector<fs::PlacedItem> items;  // sidecars left out: they follow their photo
    // But for these, which were there before it (fs::TransferResult::strangers).
    std::vector<std::filesystem::path> strangers{};
    std::vector<fs::ModeChange> modes;  // permissions only, one per item
    // Files put in the place of others that went to the trash, and those placed with them: not in
    // items. Undone by trading places again (fs::run_swap), or by moving them back.
    std::vector<fs::KeptFile> kept{};
    // The same where the old ones are gone; the undo says so.
    std::size_t replaced{0};
    std::filesystem::path root{};  // renames only: as in fs::rename_paths()
    // Moves only: TransferResult::changed_names and changed_names_lost.
    std::vector<fs::ChangedName> changed_names{};
    std::size_t changed_names_lost{0};
    // Moves only: folder created for the selection, removed with rmdir when empty on undo.
    std::filesystem::path created_folder{};  // NOLINT(readability-redundant-member-init)
};

// Rewrites paths inside operation after its created_folder was renamed from -> to.
void rename_created_folder(FileOperation& operation, const std::filesystem::path& from,
                           const std::filesystem::path& to);

// Leaves in operation what its undo or redo did not finish, for the next one: all but settled, and
// left (both as in fs::TransferResult). Empty when that is nothing.
void leave_unfinished(std::optional<FileOperation>& operation,
                      const std::vector<std::filesystem::path>& settled,
                      std::vector<fs::PlacedItem> left);

// Adds the next part of an undo or a redo done in several.
void add_part(std::optional<FileOperation>& operation, FileOperation part);

// What takes a move's items and kept files back where they came from, under the names they had: one
// transfer for each pair of folders, the kept files apart, in the order to run them: the last
// placed first, in turns.
[[nodiscard]] std::vector<fs::TransferRequest> move_back(const FileOperation& operation,
                                                         bool redo = false);

// placed in turns, run one after another: in none is a file under the name of another of them, or
// in a folder that is one. The queue looks at what is left between them (fs::UndoBatch).
[[nodiscard]] std::vector<std::vector<fs::PlacedItem>> in_turns(std::vector<fs::PlacedItem> placed);
[[nodiscard]] std::vector<std::vector<fs::KeptFile>> in_turns(std::vector<fs::KeptFile> kept);

// kept, the last photo first, each followed by its sidecars. One paste from two disks may replace
// one name twice: undone in the order it was done, files would end in each other's places. An undo
// also swaps kept before it takes the items away, a redo after it brought them.
[[nodiscard]] std::vector<fs::KeptFile> newest_first(const std::vector<fs::KeptFile>& kept);
[[nodiscard]] std::vector<fs::PlacedItem> newest_first(const std::vector<fs::PlacedItem>& items);

// How many files it replaced that went to the trash, a photo and its sidecars counted once.
[[nodiscard]] std::size_t replaced_files(const FileOperation& operation);

// What the operation did, for "Undone: ..." and "Redone: ...": "“P1.ORF” is “Lake.ORF” again",
// "12 items renamed", "3 items moved to the trash", "“a.txt” restored", "2 items back in photos",
// "“tool” can run as a program", "2 items can no longer run as programs". Empty when it only
// swapped replaced files.
[[nodiscard]] std::string describe(const FileOperation& operation);

}  // namespace nordend::views
