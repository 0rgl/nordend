#include "nordend/fs/erase.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dir_pins.hpp"
#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::fs {
namespace {

std::string error_text(int code) {
    return std::error_code{code, std::generic_category()}.message();
}

// One item to delete and what goes with it.
struct Group {
    std::filesystem::path item;
    std::string folder;  // the item's, below its trash's files/ or the request's source
    std::string name;    // as the user knows it
    std::vector<std::filesystem::path> sidecars;
    std::filesystem::path trash;  // the trash it is in; empty outside the trash
};

// The names of a folder's entries (".", ".." left out); fd stays open.
std::vector<std::string> names_in(int fd) {
    std::vector<std::string> names;
    const int copy = dup(fd);  // closedir closes the fd it is given
    if (copy < 0) {
        return names;
    }
    DIR* const dir = fdopendir(copy);
    if (dir == nullptr) {
        close(copy);
        return names;
    }
    rewinddir(dir);
    while (const dirent* const entry = readdir(dir)) {
        const std::string_view name{entry->d_name};
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
    }
    closedir(dir);
    return names;
}

std::vector<std::string> names_in(const std::filesystem::path& folder) {
    const int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    std::vector<std::string> names = names_in(fd);
    close(fd);
    return names;
}

using Mounted = std::vector<MountedItem>;

constexpr std::string_view kTrashedFiles = "files";

// The groups a file system is mounted at or in, at the item or a sidecar, leave groups for mounted
// (ErasePlan::mounted).
void leave_mounted(std::vector<Group>& groups, Mounted& mounted,
                   const std::filesystem::path& source, std::string_view mountinfo) {
    const std::vector<std::filesystem::path> points = every_mount_point(mountinfo);
    // As the mount table names a path: source or the trash resolved (once each). What is below it
    // is not: only real folders are gone through, and a link to a mount point is only a link.
    std::map<std::filesystem::path, std::filesystem::path> resolved;
    const auto named = [&](const Group& group, const std::filesystem::path& path) {
        const std::filesystem::path top =
            group.trash.empty() ? source : group.trash / kTrashedFiles;
        auto [found, fresh] = resolved.try_emplace(top);
        if (fresh) {
            std::error_code error;
            found->second = std::filesystem::weakly_canonical(top, error);
            if (error) {
                found->second = top;
            }
        }
        return found->second / group.folder / path.filename();
    };
    std::erase_if(groups, [&](const Group& group) {
        std::vector<std::filesystem::path> paths{group.item};
        paths.insert(paths.end(), group.sidecars.begin(), group.sidecars.end());
        for (const std::filesystem::path& path : paths) {
            const std::filesystem::path name = named(group, path);
            const std::vector<std::filesystem::path> within = mounts_within(name, points);
            if (!within.empty()) {
                const bool at_item = std::ranges::find(within, name) != within.end();
                mounted.push_back({.name = group.name,
                                   .point = at_item ? name : within.front(),
                                   .at_item = at_item && path == group.item});
                return true;
            }
        }
        return false;
    });
}

// The items of request (ErasePlan's comment), grouped with their sidecars; those a file system is
// mounted at or in go to mounted instead. folders gets the request's source, unless the items are
// in a trash.
std::vector<Group> groups_of(const TransferRequest& request, std::string_view mountinfo,
                             std::vector<std::string>& errors, Mounted& mounted,
                             std::optional<OpenFolders>& folders, std::string& refused) {
    std::vector<Group> groups;
    if (request.kind == TransferKind::empty_trash) {
        const std::set<std::filesystem::path> only{request.only.begin(), request.only.end()};
        for (const std::string& trash : request.names) {
            const std::filesystem::path files = std::filesystem::path{trash} / "files";
            if (is_phone_path(mountinfo, files)) {
                continue;
            }
            for (std::string& name : names_in(files)) {
                if (!only.empty() && !only.contains(files / name)) {
                    continue;
                }
                groups.push_back({.item = files / name,
                                  .folder = {},
                                  .name = std::move(name),
                                  .sidecars = {},
                                  .trash = trash});
            }
        }
        leave_mounted(groups, mounted, request.source, mountinfo);
        return groups;
    }
    if (is_trash(request.source)) {
        std::vector<std::filesystem::path> paths{request.names.begin(), request.names.end()};
        std::vector<std::expected<TrashedGroup, std::string>> found = trashed_groups(paths);
        for (std::size_t i = 0; i < paths.size(); ++i) {
            std::expected<TrashedGroup, std::string>& group = found[i];
            if (!group) {
                errors.push_back(std::move(group.error()));
                continue;
            }
            if (is_phone_path(mountinfo, group->item.parent_path())) {
                refused = phone_read_only_text();
                return {};
            }
            groups.push_back({.item = std::move(group->item),
                              .folder = {},
                              .name = group->info.original.filename().string(),
                              .sidecars = std::move(group->sidecars),
                              .trash = paths[i].parent_path().parent_path()});
        }
    } else {
        if (is_phone_path(mountinfo, request.source)) {
            refused = phone_read_only_text();
            return {};
        }
        Picked picked = by_folder(request.source, request.names);
        for (const ItemsIn& items : picked.folders) {
            const std::filesystem::path folder =
                items.folder.empty() ? request.source : request.source / items.folder;
            if (!items.folder.empty() && is_phone_path(mountinfo, folder)) {
                refused = phone_read_only_text();
                return {};
            }
            if (is_phone_mount_root(mountinfo, folder)) {
                for (const std::string& name : items.names) {
                    if (is_phone_path(mountinfo, folder / name, false)) {
                        refused = phone_read_only_text();
                        return {};
                    }
                }
            }
        }
        std::ranges::move(picked.errors, std::back_inserter(errors));
        folders.emplace(request.source, picked.disk);
        for (const ItemsIn& items : picked.folders) {
            const std::string prefix = items.folder.empty() ? "" : items.folder + "/";
            std::error_code unopened;
            const int folder = folders->at(items.folder, unopened);
            std::error_code unread;
            const std::vector<std::string> listing =
                folder < 0 ? std::vector<std::string>{} : names_at(folder, unread);
            if (sidecars_unknown(unread)) {
                errors.push_back(std::format(
                    "{}: {}", items.folder.empty() ? request.source.string() : items.folder,
                    unread.message()));
                continue;
            }
            const SidecarIndex sidecars{listing};
            for (const std::string& name : items.names) {
                const std::filesystem::path item = request.source / (prefix + name);
                struct stat info{};
                if (folder < 0 || fstatat(folder, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
                    errors.push_back(
                        std::format("{}{}: {}", prefix, name,
                                    folder < 0 ? unopened.message() : error_text(errno)));
                    continue;
                }
                Group group{.item = item,
                            .folder = items.folder,
                            .name = prefix + name,
                            .sidecars = {},
                            .trash = {}};
                if (S_ISREG(info.st_mode)) {
                    for (const std::string& sidecar : sidecars.of(name)) {
                        group.sidecars.push_back(request.source / (prefix + sidecar));
                    }
                }
                groups.push_back(std::move(group));
            }
        }
    }
    // A sidecar picked along with its photo goes with it.
    std::set<std::filesystem::path> following;
    for (const Group& group : groups) {
        following.insert(group.sidecars.begin(), group.sidecars.end());
    }
    std::erase_if(groups,
                  [&following](const Group& group) { return following.contains(group.item); });
    leave_mounted(groups, mounted, request.source, mountinfo);
    return groups;
}

// What a delete removes, counted: everything, as it all goes.
MeasureOptions counting() {
    MeasureOptions options;
    options.one_file_system = false;
    options.max_depth = std::numeric_limits<std::size_t>::max();
    options.skip_remote = false;
    options.follow_root = false;
    return options;
}

class Eraser {
public:
    Eraser(const TransferRequest& request, const core::CancelToken& token,
           const TransferCallbacks& callbacks)
        : request_{request}, token_{token}, callbacks_{callbacks} {}

    TransferResult run();

private:
    void report() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    // Removes name in the folder parent, what it holds first; false when anything stays. shown:
    // the name in messages ("Trip/P1.ORF").
    bool remove(int parent, const std::string& name, const std::string& shown);

    // Removes what the folder name in parent holds.
    bool empty_folder(int parent, const std::string& name, const struct stat& info,
                      const std::string& shown);

    // An item gone from its trash: its .trashinfo goes too.
    void forget(const Group& group, const std::filesystem::path& item, bool folder);

    const TransferRequest& request_;
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::set<std::filesystem::path> sized_;  // trashes that lost a folder: directorysizes
    TransferResult result_;
    TransferProgress progress_;
};

// NOLINTNEXTLINE(misc-no-recursion): as deep as the tree
bool Eraser::remove(int parent, const std::string& name, const std::string& shown) {
    if (transfer_stopped(token_, callbacks_)) {
        result_.cancelled = true;
        return false;
    }
    struct stat info{};
    if (fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
            return true;  // gone already
        }
        result_.errors.push_back(std::format("{}: {}", shown, error_text(errno)));
        return false;
    }
    if (S_ISDIR(info.st_mode)) {
        if (!empty_folder(parent, name, info, shown)) {
            return false;
        }
        if (unlinkat(parent, name.c_str(), AT_REMOVEDIR) != 0) {
            result_.errors.push_back(std::format("{}: {}", shown, error_text(errno)));
            return false;
        }
    } else if (unlinkat(parent, name.c_str(), 0) != 0) {
        result_.errors.push_back(std::format("{}: {}", shown, error_text(errno)));
        return false;
    }
    if (S_ISREG(info.st_mode) && info.st_nlink <= 1) {
        result_.bytes_done += static_cast<std::uint64_t>(info.st_size);  // its last link
    }
    ++result_.files_done;
    ++progress_.files_done;
    progress_.bytes_done = result_.bytes_done;
    report();
    return true;
}

// NOLINTNEXTLINE(misc-no-recursion): as deep as the tree
bool Eraser::empty_folder(int parent, const std::string& name, const struct stat& info,
                          const std::string& shown) {
    // Opened, then looked at: what is mounted there between the two is never what gets emptied.
    const int at = openat(parent, name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (at < 0) {
        result_.errors.push_back(std::format("{}: {}", shown, error_text(errno)));
        return false;
    }
    if (is_mount_root(at, parent, name)) {
        // Mounted since it was planned: another disk's files, never this delete's.
        close(at);
        result_.errors.push_back(core::trf("{}: a disk is mounted there", shown));
        return false;
    }
    constexpr mode_t open_up = S_IRWXU;
    if ((info.st_mode & open_up) != open_up && info.st_uid == geteuid()) {
        // Read-only folders (a Go module cache): opened up, they are going anyway. Through the
        // descriptor, so it is this folder (by name without /proc: it was just found no mount
        // point); a failure shows as the open's or the removal's error.
        const mode_t mode = (info.st_mode & 07777U) | open_up;
        if (chmod(std::format("/proc/self/fd/{}", at).c_str(), mode) != 0) {
            [[maybe_unused]] const int opened_up = fchmodat(parent, name.c_str(), mode, 0);
        }
    }
    const int fd = open_to_read(at);
    close(at);
    if (fd < 0) {
        result_.errors.push_back(std::format("{}: {}", shown, error_text(errno)));
        return false;
    }
    bool all = true;
    for (const std::string& child : names_in(fd)) {
        if (!remove(fd, child, std::format("{}/{}", shown, child))) {
            all = false;
            if (result_.cancelled) {
                break;
            }
        }
    }
    close(fd);
    return all;
}

void Eraser::forget(const Group& group, const std::filesystem::path& item, bool folder) {
    if (group.trash.empty()) {
        return;
    }
    unlink(info_file_of(item).c_str());
    if (folder) {
        sized_.insert(group.trash);
    }
}

TransferResult Eraser::run() {
    DirPins pins;
    if (request_.kind == TransferKind::empty_trash) {
        for (const std::string& trash : request_.names) {
            pins.pin(std::filesystem::path{trash});
        }
    } else if (is_trash(request_.source)) {
        for (const std::string& name : request_.names) {
            pins.pin_entry(std::filesystem::path{name});
        }
    } else {
        pins.pin(request_.source);
        pins.pin_entries(request_.source, request_.names);
    }
    const std::string mounts = read_proc_file(request_.mount_table);
    Mounted mounted;
    std::optional<OpenFolders> folders;
    std::vector<Group> groups =
        groups_of(request_, mounts, result_.errors, mounted, folders, result_.refused);
    if (!result_.refused.empty()) {
        return result_;
    }
    // empty_trash leaves them, as its card said; erase was asked for all or nothing.
    if (!mounted.empty() && request_.kind != TransferKind::empty_trash) {
        for (const MountedItem& item : mounted) {
            result_.errors.push_back(core::trf("{}: a disk is mounted in it", item.name));
        }
        groups.clear();
    }
    progress_.preparing = true;
    report();
    Measurer counter{counting(), token_};
    for (const Group& group : groups) {
        counter.add(group.item);
        for (const std::filesystem::path& sidecar : group.sidecars) {
            counter.add(sidecar);
        }
    }
    progress_.preparing = false;
    progress_.files_total = counter.tally().entries();
    progress_.bytes_total = counter.tally().bytes;
    report();

    std::filesystem::path opened;  // the trash folders is of
    for (const Group& group : groups) {
        if (transfer_stopped(token_, callbacks_)) {
            result_.cancelled = true;
            break;
        }
        progress_.current = group.name;
        if (group.trash != opened) {
            folders.emplace(group.trash / kTrashedFiles, std::nullopt);
            opened = group.trash;
        }
        std::error_code unopened;
        const int parent = folders->at(group.folder, unopened);
        if (parent < 0) {
            result_.errors.push_back(std::format("{}: {}", group.name, unopened.message()));
            continue;
        }
        const std::string item = group.item.filename().string();
        struct stat info{};
        const bool folder =
            fstatat(parent, item.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(info.st_mode);
        if (!remove(parent, item, group.name)) {
            if (folder) {
                sized_.insert(group.trash);  // what it held is less now
            }
            continue;  // the photo stays: its sidecars stay with it
        }
        forget(group, group.item, folder);
        result_.placed.push_back(group.name);
        result_.erased.push_back(group.item);
        if (folder) {
            result_.erased_folders.push_back(group.item);
        }
        for (const std::filesystem::path& sidecar : group.sidecars) {
            const std::string name = sidecar.filename().string();
            if (remove(parent, name, name)) {
                forget(group, sidecar, false);
            }
        }
    }

    if (request_.kind == TransferKind::empty_trash) {
        // Every .trashinfo whose item is gone, the orphans too.
        for (const std::string& name : request_.names) {
            const std::filesystem::path trash{name};
            for (const std::string& file : names_in(trash / "info")) {
                const std::filesystem::path info = trash / "info" / file;
                constexpr std::string_view suffix = ".trashinfo";
                if (!file.ends_with(suffix)) {
                    continue;
                }
                const std::string_view item =
                    std::string_view{file}.substr(0, file.size() - suffix.size());
                struct stat there{};
                if (lstat((trash / "files" / item).c_str(), &there) != 0 && errno == ENOENT) {
                    unlink(info.c_str());
                }
            }
            sized_.insert(trash);
        }
    }
    for (const std::filesystem::path& trash : sized_) {
        if (!trash.empty()) {
            prune_directory_sizes(trash);
        }
    }
    progress_.current.clear();
    report();
    return result_;
}

}  // namespace

ErasePlan plan_erase(const TransferRequest& request, const core::CancelToken& token) {
    ErasePlan plan;
    const std::string mounts = read_proc_file(request.mount_table);
    std::optional<OpenFolders> folders;
    std::vector<Group> groups =
        groups_of(request, mounts, plan.errors, plan.mounted, folders, plan.refused);
    if (!plan.refused.empty() ||
        (!plan.mounted.empty() && request.kind != TransferKind::empty_trash)) {
        return plan;  // refused whole: nothing counted, nothing to read on a dead share or phone
    }
    const std::unordered_set<std::string_view> picked{request.names.begin(), request.names.end()};
    Measurer counter{counting(), token};
    for (Group& group : groups) {
        counter.add(group.item);
        plan.items.push_back(std::move(group.item));
        plan.names.push_back(std::move(group.name));
        for (std::filesystem::path& sidecar : group.sidecars) {
            counter.add(sidecar);
            // One picked along with its photo was counted as an item by whoever picked it.
            const std::string name = is_trash(request.source)
                                         ? sidecar.string()
                                         : sidecar.lexically_relative(request.source).string();
            if (!picked.contains(name)) {
                ++plan.sidecars;
            }
            plan.items.push_back(std::move(sidecar));
        }
    }
    plan.entries = counter.tally().entries();
    plan.bytes = counter.tally().bytes;
    return plan;
}

TransferResult run_erase(const TransferRequest& request, const core::CancelToken& token,
                         const TransferCallbacks& callbacks) {
    return Eraser{request, token, callbacks}.run();
}

}  // namespace nordend::fs
