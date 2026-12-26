#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/fs/transfer.hpp"

// Batch renaming (#20): the new names of several entries of a folder, made from rules and checked
// before anything moves.
namespace nordend::fs {

// What names are searched for: plain text or a regular expression (PCRE2, Perl's syntax), compiled
// once. A name that is not valid UTF-8 is searched too. Matching is bounded: a pattern that would
// backtrack for ages on a name gives up on that name. Immutable: safe to share between threads.
class NamePattern {
public:
    static constexpr std::size_t kMaxLength = 1000;  // bytes

    struct Options {
        bool regex{false};
        bool ignore_case{false};
    };

    // An empty pattern matches nothing. error() says why one cannot be used.
    [[nodiscard]] static NamePattern compile(std::string_view pattern, Options options);

    [[nodiscard]] const std::string& error() const noexcept { return error_; }

    struct Replaced {
        std::string text;
        std::string problem;  // why nothing could be replaced; empty when text is the result
    };

    // text with every match replaced. The replacement is taken as it is for plain text; for a
    // regular expression $1, ${1} or ${name} insert a group and $$ a dollar.
    [[nodiscard]] Replaced replace(std::string_view text, std::string_view replacement) const;

    struct Compiled;

private:
    std::shared_ptr<const Compiled> compiled_;
    std::string error_;
    bool regex_{false};
};

struct RenameRules {
    enum class Part : std::uint8_t { name, extension, both };

    // Find and replace, first: in the name without its extension, the extension (without its dot)
    // or both. A folder's whole name is its name.
    std::string find;  // empty: nothing is replaced
    std::string replace;
    bool regex{false};
    bool ignore_case{false};
    Part part{Part::name};

    // Then numbering, in the items' order: the name without its extension becomes the template,
    // "{n}" the number and "{name}" the name so far ("{name} {n}", "bug-report_{n}"). Start and
    // step are kept within a billion either way, padding (zeros) within 9 digits.
    std::string numbering;  // empty: no numbers
    std::int64_t start{1};
    std::int64_t step{1};
    int padding{0};
};

struct RenameItem {
    std::string name;    // or a path ("Trip/P1.ORF"), of which only the last part changes
    bool folder{false};  // its whole name is the name: no extension, no sidecars
    bool regular{true};  // only a regular file takes darktable sidecars along
};

struct PlannedRename {
    std::string from;
    std::string to;  // from when it stays
    // Its darktable sidecars and their new names: they follow it (sidecar_renames).
    std::vector<std::pair<std::string, std::string>> sidecars;
    std::string problem;  // why it cannot be renamed so; empty when it can
};

struct RenamePlan {
    std::vector<PlannedRename> items;  // in the order given, sidecars of another item left out
    std::string error;                 // the rules cannot be used (a bad pattern): items is empty

    // Something changes, and nothing is in the way.
    [[nodiscard]] bool ready() const;
};

// The new names of items after rules. entries: every name in their folder, the items' among them,
// or paths_beside() for items of several folders. A new name is a problem when it cannot name an
// entry (name_problem) or leaves only an extension, when an entry that stays keeps it or another
// item or sidecar takes it too, or when the pattern gave up on the name. A name freed by another
// rename counts as free: chains and swaps pass, and applying them takes temporary names. A photo
// that gets a new name takes its sidecars along, also selected ones, which are left out of items.
[[nodiscard]] RenamePlan plan_renames(std::span<const RenameItem> items, const RenameRules& rules,
                                      std::span<const std::string> entries);

// One name for several items (F2 with several selected), entries as in plan_renames: each keeps
// its extension, a folder's whole name being its name. Items sharing an extension, case aside
// (folders with the files that have none), take numbers in the order given, "name 1", "name 2",
// skipping a number while an entry that stays has that name, or its sidecar's, case aside
// (Unicode case folding), or it would change which photo a darktable sidecar goes with. One alone
// with its extension takes the name as it is, else "name 2", "name 3" (as keep both). Selected
// sidecars of a selected photo follow it; problems as in plan_renames. keep (Enter on an item's
// name unchanged): that item, named so already, keeps its name, and the others sharing its
// extension take numbers from 2; when it cannot (a sidecar that follows its photo, another name),
// nothing changes.
[[nodiscard]] RenamePlan plan_one_name(std::span<const RenameItem> items, std::string_view name,
                                       std::span<const std::string> entries,
                                       std::string_view keep = {});

struct NameChange {
    std::string from;
    std::string to;

    bool operator==(const NameChange&) const = default;
};

struct BatchRenamed {
    std::vector<NameChange> renamed;  // the changes made, as asked: all of them, or none
    std::size_t sidecars{0};          // darktable sidecars that followed
    std::string problem;              // why nothing was renamed, ready to show; empty when all were
    // When putting things back failed too: where each such entry is now, ready to show.
    std::vector<std::string> stranded;
};

// Renames entries of directory all at once (a plan_renames() plan's items), each with the darktable
// sidecars it has now. A rename goes once nothing stands on its new name, so a chain goes from its
// end; only a cycle (a swap), or a change of case where case does not count, takes a hidden name
// first. Nothing is ever replaced (RENAME_NOREPLACE; a check first on file systems without it).
// When a step fails, the steps done are undone in reverse: all or nothing. Changes naming anything
// but an entry of directory, or two wanting one name, are refused. Blocking: run it on a worker.
[[nodiscard]] BatchRenamed rename_batch(
    const std::filesystem::path& directory, std::span<const NameChange> changes,
    const std::filesystem::path& mount_table = "/proc/self/mountinfo");

struct PathsRenamed {
    std::filesystem::path root;       // as given
    std::vector<PlacedItem> renamed;  // a folder's together; with a problem, what kept its new name
    std::size_t sidecars{0};
    std::string problem;
    std::vector<std::string> stranded;  // as BatchRenamed's
};

// rename_batch() for entries of several folders: all of them or none. What is inside a renamed
// folder has to come before it. A folder reached from root through a link, or on another disk, is
// refused; an empty root allows any.
[[nodiscard]] PathsRenamed rename_paths(
    const std::filesystem::path& root, std::span<const PlacedItem> changes,
    const std::filesystem::path& mount_table = "/proc/self/mountinfo");

// The paths below root of everything in the folders that hold paths.
[[nodiscard]] std::vector<std::string> paths_beside(const std::filesystem::path& root,
                                                    std::span<const RenameItem> paths);

}  // namespace nordend::fs
