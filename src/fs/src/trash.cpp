#include "nordend/fs/trash.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dir_pins.hpp"
#include "names.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/utf8.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/places.hpp"
#include "replaced.hpp"
#include "trash_files.hpp"

namespace nordend::fs {
namespace {

constexpr std::string_view kSizes = "directorysizes";
// A .trashinfo is two lines; on another disk it is whatever that disk holds. Larger: left out.
constexpr std::size_t kMaxInfoBytes = std::size_t{64} * 1024;

std::error_code last_error() { return {errno, std::generic_category()}; }

// Whether path is under top, both normal: below it, not top itself.
bool strictly_under(const std::filesystem::path& path, const std::filesystem::path& top) {
    auto at = path.begin();
    for (const std::filesystem::path& part : top) {
        if (part.empty()) {
            continue;  // the trailing "" of "/media/disk/"
        }
        if (at == path.end() || *at != part) {
            return false;
        }
        ++at;
    }
    return at != path.end() && !at->empty();
}

std::optional<struct stat> status_of(const std::filesystem::path& path, int at = AT_FDCWD) {
    struct stat info{};
    if (fstatat(at, path.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return std::nullopt;
    }
    return info;
}

// mkdir that is fine with a folder already there.
std::error_code make_directory(const std::filesystem::path& path) {
    if (mkdir(path.c_str(), 0700) == 0 || errno == EEXIST) {
        return {};
    }
    return last_error();
}

// mkdir -p, the folders made private (the home trash and, when missing, its parents).
// NOLINTNEXTLINE(misc-no-recursion): as deep as the path
std::error_code make_directories(const std::filesystem::path& path) {
    if (status_of(path)) {
        return {};
    }
    if (path.has_parent_path() && path.parent_path() != path) {
        if (const std::error_code error = make_directories(path.parent_path())) {
            return error;
        }
    }
    return make_directory(path);
}

// Writes all of text to fd.
std::error_code write_all(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t written = write(fd, text.data(), text.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return last_error();
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
    return {};
}

std::string unescape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int high = hex(text[i + 1]);
            const int low = hex(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4U) | low));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

// What du -B1 says: the blocks of path and everything in it, a hard link counted once.
// Returns nullopt if stopped before finishing so directorysizes stays accurate.
std::optional<std::uint64_t> disk_usage(const std::filesystem::path& path,
                                        const core::CancelToken& token,
                                        const TransferCallbacks& callbacks) {
    if (transfer_stopped(token, callbacks)) {
        return std::nullopt;
    }
    std::uint64_t bytes = 0;
    std::set<std::pair<dev_t, ino_t>> linked;
    const auto add = [&](const struct stat& info) {
        if (info.st_nlink > 1 && !S_ISDIR(info.st_mode) &&
            !linked.emplace(info.st_dev, info.st_ino).second) {
            return;
        }
        bytes += static_cast<std::uint64_t>(info.st_blocks) * 512U;
    };
    if (const std::optional<struct stat> info = status_of(path)) {
        add(*info);
    }
    std::error_code ignored;
    for (std::filesystem::recursive_directory_iterator it{path, ignored}, end; it != end;
         it.increment(ignored)) {
        if (transfer_stopped(token, callbacks)) {
            return std::nullopt;
        }
        if (const std::optional<struct stat> info = status_of(it->path())) {
            add(*info);
        }
    }
    return bytes;
}

// A trashed folder, for directorysizes.
struct SizedFolder {
    std::string name;  // in files/
    std::uint64_t bytes{0};
    std::int64_t info_mtime{0};
};

// Adds folders to trash/directorysizes: through a temporary renamed over it, as the
// specification asks; lines of folders no longer in files/ are dropped.
void add_directory_sizes(const std::filesystem::path& trash,
                         const std::vector<SizedFolder>& folders) {
    std::unordered_set<std::string_view> updated;
    updated.reserve(folders.size());
    for (const SizedFolder& folder : folders) {
        updated.insert(folder.name);
    }
    std::string text;
    {
        std::ifstream in{trash / kSizes};
        std::string line;
        while (std::getline(in, line)) {
            const std::size_t last = line.rfind(' ');
            if (last == std::string::npos) {
                continue;
            }
            const std::string name = unescape(std::string_view{line}.substr(last + 1));
            if (name.empty() || name.find('/') != std::string::npos ||
                !status_of(trash / "files" / name) || updated.contains(name)) {
                continue;
            }
            text += line;
            text += '\n';
        }
    }
    for (const SizedFolder& folder : folders) {
        text += std::format("{} {} {}\n", folder.bytes, folder.info_mtime,
                            escape_path(folder.name, false));
    }
    std::string pattern = (trash / std::format("{}.XXXXXX", kSizes)).string();
    const int fd = mkostemp(pattern.data(), O_CLOEXEC);
    if (fd < 0) {
        return;  // a cache: it can be made again later
    }
    const bool written = !write_all(fd, text) && fchmod(fd, 0600) == 0;
    if (close(fd) != 0 || !written || std::rename(pattern.c_str(), (trash / kSizes).c_str()) != 0) {
        unlink(pattern.c_str());
    }
}

// name with bytes dropped from its front (at a UTF-8 character's start) so that extra more fit
// in NAME_MAX; empty when nothing would be left.
std::string shorten_front(const std::string& name, std::size_t extra) {
    if (extra >= NAME_MAX) {
        return {};
    }
    std::size_t cut = name.size() > NAME_MAX - extra ? name.size() - (NAME_MAX - extra) : 0;
    while (cut < name.size() && (static_cast<unsigned char>(name[cut]) & 0xC0U) == 0x80U) {
        ++cut;
    }
    return name.substr(cut);
}

class Trasher {
public:
    Trasher(const TransferRequest& request, const core::CancelToken& token,
            const TransferCallbacks& callbacks)
        : request_{request}, token_{token}, callbacks_{callbacks} {}

    TransferResult run();

private:
    void report() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    // TransferResult::settled.
    void settle(const std::string& name) {
        if (request_.undo) {
            result_.settled.push_back(request_.source / name);
        }
    }

    void error(const std::string& where, const std::error_code& code) {
        result_.errors.push_back(std::format("{}: {}", where, code.message()));
    }

    // Trashes file in folder: where it went in files/; nullopt when it stays.
    std::optional<std::filesystem::path> trash_item(const std::string& folder,
                                                    const std::string& file);

    // The trash for the items of folder, made if needed; nullopt and refused set when none.
    std::optional<TrashDir> find_trash(const std::filesystem::path& folder);

    const TransferRequest& request_;
    Gone gone_{request_.fstab};
    std::unordered_set<std::string> strangers_{strangers_of(request_)};
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::filesystem::path source_;  // canonical
    std::optional<OpenFolders> open_;
    TrashDir trash_;
    std::vector<SizedFolder> folders_;
    TransferResult result_;
    TransferProgress progress_;
};

std::optional<TrashDir> Trasher::find_trash(const std::filesystem::path& folder) {
    struct stat info{};
    if (stat(folder.c_str(), &info) != 0) {
        result_.refused = std::format("{}: {}", folder.string(), last_error().message());
        return std::nullopt;
    }
    const std::filesystem::path& home = request_.destination;
    if (!home.empty() && request_.trash_top.empty()) {
        const auto refuse = [&](const std::error_code& why) {
            result_.refused =
                core::trf("Cannot make the trash {}: {}", home.string(), why.message());
            return std::nullopt;
        };
        if (const std::error_code made = make_directories(home)) {
            return refuse(made);
        }
        struct stat there{};
        if (stat(home.c_str(), &there) == 0 && there.st_dev == info.st_dev) {
            const std::expected<TrashDir, std::error_code> ready = ready_home_trash(home);
            return ready ? std::optional<TrashDir>{*ready} : refuse(ready.error());
        }
    }
    const std::filesystem::path top =
        request_.trash_top.empty() ? mount_top(folder) : request_.trash_top;
    std::error_code why;
    std::optional<TrashDir> trash = top_trash(top, geteuid(), why);
    if (!trash) {
        result_.refused = core::trf("No trash on the disk of {}: {} cannot hold one ({})",
                                    folder.filename().string(), top.string(), why.message());
    }
    return trash;
}

std::optional<std::filesystem::path> Trasher::trash_item(const std::string& folder,
                                                         const std::string& file) {
    const std::string name = folder.empty() ? file : std::format("{}/{}", folder, file);
    const std::filesystem::path item = source_ / name;
    std::error_code unopened;
    const int at = open_->at(folder, unopened);
    const std::optional<struct stat> info = at < 0 ? std::nullopt : status_of(file, at);
    if (!info) {
        error(name, at < 0 ? unopened : last_error());
        return std::nullopt;
    }
    for (int id = 1;; ++id) {
        const std::expected<TrashSlot, std::error_code> slot = take_slot(trash_, item, id);
        if (!slot) {
            error(name, slot.error());
            return std::nullopt;
        }
        const std::error_code moved = rename_new_at(at, file, slot->item);
        if (moved) {
            unlink(slot->info.c_str());
            if (moved == std::errc::file_exists) {
                continue;  // files/ holds one without its info: leave it be
            }
            if (moved == std::errc::cross_device_link) {
                result_.errors.push_back(
                    core::trf("{}: on another disk than its trash (a mount point?)", name));
            } else {
                error(name, moved);
            }
            return std::nullopt;
        }
        if (S_ISDIR(info->st_mode)) {
            if (const std::optional<std::uint64_t> bytes =
                    disk_usage(slot->item, token_, callbacks_)) {
                struct stat written_info{};
                stat(slot->info.c_str(), &written_info);
                folders_.push_back(
                    {.name = slot->item.filename().string(),
                     .bytes = *bytes,
                     .info_mtime = static_cast<std::int64_t>(written_info.st_mtime)});
            } else {
                result_.cancelled = true;
            }
        }
        ++progress_.files_done;
        ++result_.files_done;
        report();
        return slot->item;
    }
}

TransferResult Trasher::run() {
    const std::string mounts = read_proc_file(request_.mount_table);
    if (is_phone_path(mounts, request_.source)) {
        result_.refused = phone_read_only_text();
        return result_;
    }
    std::error_code canonical;
    source_ = std::filesystem::canonical(request_.source, canonical);
    if (canonical) {
        result_.refused = std::format("{}: {}", request_.source.string(), canonical.message());
        return result_;
    }
    DirPins pins;
    pins.pin(source_);
    pins.pin_entries(source_, request_.names);
    Picked picked = by_folder(source_, request_.names);
    for (const ItemsIn& items : picked.folders) {
        const std::filesystem::path folder =
            items.folder.empty() ? source_ : source_ / items.folder;
        if (!items.folder.empty() && is_phone_path(mounts, folder)) {
            result_.refused = phone_read_only_text();
            return result_;
        }
        if (is_phone_mount_root(mounts, folder)) {
            for (const std::string& name : items.names) {
                if (is_phone_path(mounts, folder / name, false)) {
                    result_.refused = phone_read_only_text();
                    return result_;
                }
            }
        }
    }
    result_.errors = std::move(picked.errors);
    if (picked.folders.empty()) {
        return result_;
    }
    std::optional<TrashDir> trash = find_trash(source_ / picked.folders.front().folder);
    if (!trash) {
        return result_;
    }
    trash_ = std::move(*trash);
    pins.pin(trash_.path);
    const std::filesystem::path trash_path =
        std::filesystem::weakly_canonical(trash_.path, canonical);
    const auto within = [](const std::filesystem::path& inner, const std::filesystem::path& outer) {
        const auto [end, rest] = std::ranges::mismatch(outer, inner);
        return end == outer.end();
    };
    if (within(source_, trash_path)) {
        result_.refused = core::tr("These are in the trash already");
        return result_;
    }

    struct Group {
        std::string folder;
        std::string name;
        std::vector<std::string> sidecars;

        [[nodiscard]] std::string path(const std::string& file) const {
            return folder.empty() ? file : std::format("{}/{}", folder, file);
        }
    };

    open_.emplace(source_, picked.disk);
    // The items and their sidecars; a sidecar picked along with its photo goes with it.
    std::vector<Group> groups;
    for (const ItemsIn& items : picked.folders) {
        const std::string prefix = items.folder.empty() ? "" : items.folder + "/";
        std::error_code unopened;
        const int folder = open_->at(items.folder, unopened);
        std::error_code unread;
        const std::vector<std::string> listing =
            folder < 0 ? std::vector<std::string>{} : names_at(folder, unread);
        if (sidecars_unknown(unread)) {
            error(items.folder.empty() ? source_.string() : items.folder, unread);
            continue;
        }
        const SidecarIndex sidecars{listing};
        for (const std::string& item : items.names) {
            const std::string name = prefix + item;
            const std::optional<struct stat> info =
                folder < 0 ? std::nullopt : status_of(item, folder);
            if (!info) {
                error(name, folder < 0 ? unopened : last_error());
                if (gone_(source_ / name)) {
                    settle(name);
                }
                continue;
            }
            if (within(trash_path, source_ / name)) {
                result_.errors.push_back(core::trf("{}: it holds the trash", name));
                continue;
            }
            if (within(source_ / name, trash_path)) {
                result_.errors.push_back(core::trf("{}: in the trash already", name));
                continue;
            }
            Group& group =
                groups.emplace_back(Group{.folder = items.folder, .name = item, .sidecars = {}});
            if (S_ISREG(info->st_mode)) {
                group.sidecars = sidecars.of(item);
                std::erase_if(group.sidecars, [&](const std::string& sidecar) {
                    return strangers_.contains((request_.source / group.path(sidecar)).native());
                });
            }
        }
    }
    std::unordered_set<std::string> following;
    for (const Group& group : groups) {
        for (const std::string& sidecar : group.sidecars) {
            following.insert(group.path(sidecar));
        }
    }
    std::erase_if(groups, [&following](const Group& item) {
        return following.contains(item.path(item.name));
    });
    for (const Group& group : groups) {
        progress_.files_total += 1 + group.sidecars.size();
    }
    report();

    for (const Group& group : groups) {
        if (transfer_stopped(token_, callbacks_)) {
            result_.cancelled = true;
            break;
        }
        const std::string name = group.path(group.name);
        progress_.current = name;
        const std::optional<std::filesystem::path> trashed = trash_item(group.folder, group.name);
        if (!trashed) {
            continue;  // the photo stays: its sidecars stay with it
        }
        result_.placed.push_back(name);
        result_.items.push_back({.from = source_ / name, .to = *trashed});
        settle(name);
        for (const std::string& sidecar : group.sidecars) {
            if (trash_item(group.folder, sidecar)) {
                settle(group.path(sidecar));
            } else if (request_.undo) {
                const std::filesystem::path stays = request_.source / group.path(sidecar);
                result_.left.push_back({.from = stays, .to = stays});
            }
        }
    }
    if (!folders_.empty()) {
        add_directory_sizes(trash_.path, folders_);
    }
    if (!result_.placed.empty() && !trash_.relative_to.empty()) {
        const std::vector<std::filesystem::path> points = mount_points(mounts);
        if (std::ranges::find(points, trash_.relative_to) == points.end()) {
            result_.trash_top = trash_.relative_to;
        }
    }
    progress_.current.clear();
    report();
    return result_;
}

// File system types whose mount points are not looked into for a trash. The kernel's own, which
// hold none. autofs: an automount not mounted yet, which looking would mount (a network share, a
// disk spun up); once mounted, the same point has a second line with its real type. Network
// ones: a server that is gone holds the look, and the worker, for as long as it is gone.
constexpr auto kNoTrashTypes = std::to_array<std::string_view>({
    // the kernel's own
    "binfmt_misc",
    "bpf",
    "cgroup",
    "cgroup2",
    "configfs",
    "debugfs",
    "devpts",
    "devtmpfs",
    "efivarfs",
    "fuse.aft-mtp-mount",
    "fuse.gphotofs",
    "fuse.gvfsd-fuse",
    "fuse.jmtpfs",
    "fuse.kio-fuse",
    "fuse.mtpfs",
    "fuse.portal",
    "fuse.simple-mtpfs",
    "fusectl",
    "hugetlbfs",
    "mqueue",
    "nfsd",
    "proc",
    "pstore",
    "rpc_pipefs",
    "securityfs",
    "selinuxfs",
    "sysfs",
    "tracefs",
    // an automount not mounted yet
    "autofs",
    // network
    "afs",
    "ceph",
    "cifs",
    "fuse.glusterfs",
    "fuse.rclone",
    "fuse.sshfs",
    "glusterfs",
    "ncpfs",
    "nfs",
    "nfs4",
    "smb3",
    "smbfs",
});

// A mountinfo line's file system type: the first field after " - ".
std::string_view mount_type(std::string_view line) {
    const std::size_t separator = line.find(" - ");
    if (separator == std::string_view::npos) {
        return {};
    }
    const std::string_view rest = line.substr(separator + 3);
    return rest.substr(0, rest.find(' '));
}

std::vector<std::filesystem::path> parse_mount_points(std::string_view text) {
    std::vector<std::filesystem::path> points;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (std::ranges::find(kNoTrashTypes, mount_type(line)) != kNoTrashTypes.end()) {
            continue;
        }
        for (int field = 0; field < 4 && !line.empty(); ++field) {
            line.remove_prefix(std::min(line.find(' '), line.size()));
            line.remove_prefix(line.empty() ? 0 : 1);
        }
        const std::string_view escaped = line.substr(0, line.find(' '));
        std::string point;
        for (std::size_t i = 0; i < escaped.size(); ++i) {
            if (escaped[i] == '\\' && i + 3 < escaped.size()) {
                const int value = ((escaped[i + 1] - '0') * 64) + ((escaped[i + 2] - '0') * 8) +
                                  (escaped[i + 3] - '0');
                point.push_back(static_cast<char>(value));
                i += 3;
                continue;
            }
            point.push_back(escaped[i]);
        }
        if (point.starts_with('/')) {
            points.emplace_back(std::move(point));
        }
    }
    return points;
}

bool is_folder(const std::filesystem::path& path) {
    const std::optional<struct stat> info = status_of(path);
    return info && S_ISDIR(info->st_mode);
}

// A trash dir of the user's with its two folders.
bool usable_trash(const std::filesystem::path& dir, uid_t uid) {
    const std::optional<struct stat> info = status_of(dir);
    return info && S_ISDIR(info->st_mode) && info->st_uid == uid && is_folder(dir / "files") &&
           is_folder(dir / "info");
}

// True when path is an absolute path of existing directories with no symbolic link component.
bool real_dir_path(const std::filesystem::path& path) {
    if (!path.is_absolute()) {
        return false;
    }
    std::filesystem::path current;
    for (const std::filesystem::path& part : path) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            return false;
        }
        current /= part;
        const std::optional<struct stat> info = status_of(current);
        if (!info || !S_ISDIR(info->st_mode)) {
            return false;
        }
    }
    return !current.empty();
}

// mkdir -p with mode for the folders made (a restored item's folder: the usual 0777 less the
// umask, not the trash's private 0700). Folders newly made here are appended to created when given.
// NOLINTNEXTLINE(misc-no-recursion): as deep as the path
std::error_code make_folders(const std::filesystem::path& path,
                             std::vector<std::filesystem::path>* created = nullptr) {
    if (status_of(path)) {
        return {};
    }
    if (path.has_parent_path() && path.parent_path() != path) {
        if (const std::error_code error = make_folders(path.parent_path(), created)) {
            return error;
        }
    }
    if (mkdir(path.c_str(), 0777) == 0) {
        if (created != nullptr) {
            created->push_back(path);
        }
        return {};
    }
    if (errno == EEXIST) {
        return {};
    }
    return last_error();
}

// Whether a restore into directory can be a rename from the trash folder files: the nearest
// folder of directory that exists, links followed (a link on the disk can lead off it), is on
// the same mount (a rename between two mounts of one file system fails too). An error other than
// a missing folder is returned as it is.
std::error_code same_mount(const std::filesystem::path& files, std::filesystem::path directory,
                           bool& same) {
    std::error_code error;
    const std::optional<std::uint64_t> trash = mount_of(files, error);
    if (!trash) {
        return error;
    }
    std::optional<std::uint64_t> there = mount_of(directory, error);
    while (!there && error == std::errc::no_such_file_or_directory &&
           directory.has_relative_path()) {
        directory = directory.parent_path();
        error.clear();
        there = mount_of(directory, error);
    }
    if (!there) {
        return error;
    }
    same = *there == *trash;
    return {};
}

// An item found in a trash for restoring.
struct Found {
    std::filesystem::path item;       // in files/
    std::filesystem::path info_file;  // in info/
    TrashInfo info;
    std::int64_t deleted_s{0};
    bool has_deleted{false};
    bool directory{false};
    bool regular{false};
};

// Parses DeletionDate ("YYYY-MM-DDTHH:MM:SS") into seconds; false when malformed.
bool parse_deletion_date(std::string_view text, std::int64_t& seconds) {
    if (text.size() < 19 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':') {
        return false;
    }
    const auto parse = [&](std::size_t pos, std::size_t len, int& out) {
        const char* const first = text.data() + pos;
        const char* const last = first + len;
        if (first[0] < '0' || first[0] > '9') {
            return false;
        }
        const auto [end, ec] = std::from_chars(first, last, out);
        return ec == std::errc{} && end == last;
    };
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!parse(0, 4, year) || !parse(5, 2, month) || !parse(8, 2, day) || !parse(11, 2, hour) ||
        !parse(14, 2, minute) || !parse(17, 2, second)) {
        return false;
    }
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 ||
        minute > 59 || second < 0 || second > 59) {
        return false;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{year},
                                          std::chrono::month{static_cast<unsigned>(month)},
                                          std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok()) {
        return false;
    }
    const std::int64_t days = std::chrono::sys_days{ymd}.time_since_epoch().count();
    seconds = (days * 86400) + (static_cast<std::int64_t>(hour) * 3600) +
              (static_cast<std::int64_t>(minute) * 60) + second;
    return true;
}

std::uint64_t date_distance(const Found& a, const Found& b) {
    if (!a.has_deleted || !b.has_deleted) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return a.deleted_s >= b.deleted_s ? static_cast<std::uint64_t>(a.deleted_s - b.deleted_s)
                                      : static_cast<std::uint64_t>(b.deleted_s - a.deleted_s);
}

// Extracts the collision suffix added to orig_name to produce files_name ("" when unchanged).
bool trash_tag(std::string_view files_name, std::string_view orig_name, std::string_view& tag) {
    if (files_name == orig_name) {
        tag = {};
        return true;
    }
    if (files_name.starts_with(orig_name)) {
        tag = files_name.substr(orig_name.size());
        return true;
    }
    const std::size_t dot = orig_name.find('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string_view prefix = orig_name.substr(0, dot);
    const std::string_view suffix = orig_name.substr(dot);
    if (files_name.size() >= orig_name.size() && files_name.starts_with(prefix) &&
        files_name.ends_with(suffix)) {
        tag = files_name.substr(prefix.size(), files_name.size() - orig_name.size());
        return true;
    }
    return false;
}

bool files_name_match(const Found& sidecar, const Found& photo) {
    const std::string sidecar_file = sidecar.item.filename().string();
    const std::string photo_file = photo.item.filename().string();
    if (sidecar_file == photo_file + ".xmp") {
        return true;
    }
    std::string_view sidecar_tag;
    std::string_view photo_tag;
    return trash_tag(sidecar_file, sidecar.info.original.filename().string(), sidecar_tag) &&
           trash_tag(photo_file, photo.info.original.filename().string(), photo_tag) &&
           sidecar_tag == photo_tag;
}

// The items of one trash with their info, read once per trash; those read before an error too.
std::vector<Found> read_trash(const std::filesystem::path& trash, std::error_code& error) {
    std::vector<Found> found;
    const std::filesystem::path base = relative_base(trash);
    for (std::filesystem::directory_iterator it{trash / "info", error}, end; !error && it != end;
         it.increment(error)) {
        const std::filesystem::directory_entry& entry = *it;
        const std::string file = entry.path().filename().string();
        if (!file.ends_with(kInfoSuffix)) {
            continue;
        }
        const core::TextFile text = core::read_text_file(entry.path(), kMaxInfoBytes);
        std::optional<TrashInfo> info = parse_trash_info(text.text, base);
        const std::filesystem::path item =
            trash / "files" / file.substr(0, file.size() - kInfoSuffix.size());
        const std::optional<struct stat> status = status_of(item);
        if (!info || !status) {
            continue;
        }
        std::int64_t deleted_s = 0;
        const bool has_deleted = parse_deletion_date(info->deleted, deleted_s);
        found.push_back({.item = item,
                         .info_file = entry.path(),
                         .info = std::move(*info),
                         .deleted_s = deleted_s,
                         .has_deleted = has_deleted,
                         .directory = S_ISDIR(status->st_mode),
                         .regular = S_ISREG(status->st_mode)});
    }
    if (error == std::errc::no_such_file_or_directory) {
        error.clear();
    }
    return found;
}

// One trash's items read for restoring, found by their path, with their darktable sidecars.
class Trashed {
public:
    explicit Trashed(const std::filesystem::path& trash) : found_{read_trash(trash, unread_)} {
        for (std::size_t i = 0; i < found_.size(); ++i) {
            const Found& item = found_[i];
            by_item_.emplace(item.item, i);
            const auto [it, added] = by_original_.try_emplace(item.info.original);
            it->second.push_back(i);
            if (added) {
                folders_[item.info.original.parent_path()].names.push_back(
                    item.info.original.filename().string());
            }
        }
    }

    // The item at path (in files/), or why it cannot go, ready to show.
    [[nodiscard]] std::expected<Found, std::string> find(const std::filesystem::path& path) const {
        const auto it = by_item_.find(path);
        const bool here = it != by_item_.end();
        if (sidecars_unknown(unread_) && (!here || found_[it->second].regular)) {
            return std::unexpected{
                std::format("{}: {}", path.filename().string(), unread_.message())};
        }
        if (!here) {
            return std::unexpected{
                core::trf("{}: not in the trash any more", path.filename().string())};
        }
        return found_[it->second];
    }

    // The darktable sidecars that go with item (a regular file) when it leaves the trash: each
    // sidecar belongs to at most one photo (closest DeletionDate, tie broken by files/ name).
    // undo: only those trashed with it. A photo is trashed first, so an older one is not its.
    // strangers: neither photos nor sidecars here.
    [[nodiscard]] std::vector<Found> sidecars(
        const Found& item, bool undo = false,
        const std::unordered_set<std::string>& strangers = {}) {
        std::vector<Found> sidecars;
        if (!item.regular) {
            return sidecars;
        }
        const auto self = by_item_.find(item.item);
        if (self == by_item_.end()) {
            return sidecars;
        }
        const std::size_t item_index = self->second;
        const std::filesystem::path folder = item.info.original.parent_path();
        Folder& names = folders_[folder];
        if (!names.index) {
            names.index.emplace(names.names);
        }
        std::vector<std::size_t> photos;
        if (const auto pit = by_original_.find(item.info.original); pit != by_original_.end()) {
            for (const std::size_t idx : pit->second) {
                if (found_[idx].regular && !strangers.contains(found_[idx].item.native())) {
                    photos.push_back(idx);
                }
            }
        }
        if (photos.empty()) {
            return sidecars;
        }
        const auto all_dated = [this](const std::vector<std::size_t>& list) {
            return std::ranges::all_of(list,
                                       [this](std::size_t idx) { return found_[idx].has_deleted; });
        };
        const bool photos_dated = all_dated(photos);
        for (const std::string& sidecar_name :
             names.index->of(item.info.original.filename().string())) {
            const auto xit = by_original_.find(folder / sidecar_name);
            if (xit == by_original_.end() || xit->second.empty()) {
                continue;
            }
            std::vector<std::size_t> xmps = xit->second;
            if (undo) {
                std::erase_if(xmps, [&](std::size_t xmp) {
                    return strangers.contains(found_[xmp].item.native()) ||
                           (item.has_deleted && found_[xmp].has_deleted &&
                            found_[xmp].deleted_s < item.deleted_s);
                });
            }
            if (photos.size() == 1 && xmps.size() == 1) {
                sidecars.push_back(found_[xmps[0]]);
                continue;
            }
            // Names break ties only when each photo can have its own sidecar; any missing or
            // malformed date disables date-distance matching.
            const bool use_names = xmps.size() == photos.size();
            const bool use_dates = photos_dated && all_dated(xmps);
            std::vector<std::size_t> owned;
            for (const std::size_t xmp : xmps) {
                if (owner_of(xmp, photos, use_dates, use_names) == item_index) {
                    owned.push_back(xmp);
                }
            }
            if (owned.size() == 1) {
                sidecars.push_back(found_[owned[0]]);
            } else if (owned.size() > 1) {
                const std::size_t best = best_sidecar(item_index, owned, use_dates, use_names);
                if (best != kNoMatch) {
                    sidecars.push_back(found_[best]);
                }
            }
        }
        return sidecars;
    }

private:
    static constexpr std::size_t kNoMatch = std::numeric_limits<std::size_t>::max();

    // The unique photo in photos closest to xmp, or kNoMatch on an unresolvable tie.
    [[nodiscard]] std::size_t owner_of(std::size_t xmp, const std::vector<std::size_t>& photos,
                                       bool use_dates, bool use_names) const {
        if (photos.size() == 1) {
            return photos[0];
        }
        if (!use_dates && !use_names) {
            return kNoMatch;
        }
        std::uint64_t best_dist = std::numeric_limits<std::uint64_t>::max();
        bool best_name = false;
        std::size_t winner = kNoMatch;
        bool tied = false;
        for (const std::size_t photo : photos) {
            const std::uint64_t dist = use_dates ? date_distance(found_[xmp], found_[photo]) : 0;
            const bool name = use_names && files_name_match(found_[xmp], found_[photo]);
            const bool better =
                winner == kNoMatch || dist < best_dist || (dist == best_dist && name && !best_name);
            if (better) {
                best_dist = dist;
                best_name = name;
                winner = photo;
                tied = false;
            } else if (dist == best_dist && name == best_name) {
                tied = true;
            }
        }
        return tied ? kNoMatch : winner;
    }

    // The unique sidecar in owned closest to photo, or kNoMatch on an unresolvable tie.
    [[nodiscard]] std::size_t best_sidecar(std::size_t photo, const std::vector<std::size_t>& owned,
                                           bool use_dates, bool use_names) const {
        if (!use_dates && !use_names) {
            return kNoMatch;
        }
        std::uint64_t best_dist = std::numeric_limits<std::uint64_t>::max();
        bool best_name = false;
        std::size_t winner = kNoMatch;
        bool tied = false;
        for (const std::size_t xmp : owned) {
            const std::uint64_t dist = use_dates ? date_distance(found_[xmp], found_[photo]) : 0;
            const bool name = use_names && files_name_match(found_[xmp], found_[photo]);
            const bool better =
                winner == kNoMatch || dist < best_dist || (dist == best_dist && name && !best_name);
            if (better) {
                best_dist = dist;
                best_name = name;
                winner = xmp;
                tied = false;
            } else if (dist == best_dist && name == best_name) {
                tied = true;
            }
        }
        return tied ? kNoMatch : winner;
    }

    struct Folder {
        std::vector<std::string> names;
        std::optional<SidecarIndex> index;  // over names, made when first asked
    };

    std::error_code unread_;
    std::vector<Found> found_;
    std::map<std::filesystem::path, std::size_t> by_item_;
    std::map<std::filesystem::path, std::vector<std::size_t>> by_original_;
    std::map<std::filesystem::path, Folder> folders_;  // by the folder trashed from
};

class Restorer {
public:
    Restorer(const TransferRequest& request, const core::CancelToken& token,
             const TransferCallbacks& callbacks)
        : request_{request},
          token_{token},
          callbacks_{callbacks},
          replaced_{request.trash, {}, request.mount_table} {}

    TransferResult run();

private:
    void report() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    void settle(const std::filesystem::path& item) {
        if (request_.undo) {
            result_.settled.push_back(item);
        }
    }

    void error(const std::string& where, const std::error_code& code) {
        result_.errors.push_back(std::format("{}: {}", where, code.message()));
    }

    Trashed& trash_of(const std::filesystem::path& trash) {
        return trashes_.try_emplace(trash, trash).first->second;
    }

    // Moves one item to directory/name; nullopt when it stays.
    std::optional<KeptFile> put_back(const Found& item, const std::filesystem::path& directory,
                                     const std::string& name, bool replace);

    const TransferRequest& request_;
    Gone gone_{request_.fstab};
    std::unordered_set<std::string> strangers_{strangers_of(request_)};
    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    std::map<std::filesystem::path, Trashed> trashes_;
    ReplacedFiles replaced_;
    TransferResult result_;
    TransferProgress progress_;
};

// True when from and to are proven to be two distinct directory entries (hard links) to the same
// non-directory inode, never one entry seen through a symlinked folder or a second mount.
bool separate_hard_links(const std::filesystem::path& from, const std::filesystem::path& to) {
    struct stat from_dir{};
    struct stat to_dir{};
    if (stat(from.parent_path().c_str(), &from_dir) != 0 ||
        stat(to.parent_path().c_str(), &to_dir) != 0) {
        return false;
    }
    if (from_dir.st_dev == to_dir.st_dev && from_dir.st_ino == to_dir.st_ino) {
        return false;
    }
    struct statx from_stx{};
    struct statx to_stx{};
    constexpr unsigned kMask = STATX_TYPE | STATX_NLINK | STATX_INO | STATX_MNT_ID;
    if (statx(AT_FDCWD, from.c_str(), AT_SYMLINK_NOFOLLOW, kMask, &from_stx) != 0 ||
        statx(AT_FDCWD, to.c_str(), AT_SYMLINK_NOFOLLOW, kMask, &to_stx) != 0) {
        return false;
    }
    if ((from_stx.stx_mask & kMask) != kMask || (to_stx.stx_mask & kMask) != kMask) {
        return false;
    }
    if (S_ISDIR(from_stx.stx_mode) || S_ISDIR(to_stx.stx_mode) || from_stx.stx_nlink < 2 ||
        from_stx.stx_dev_major != to_stx.stx_dev_major ||
        from_stx.stx_dev_minor != to_stx.stx_dev_minor || from_stx.stx_ino != to_stx.stx_ino ||
        from_stx.stx_mnt_id != to_stx.stx_mnt_id) {
        return false;
    }
    const auto mount_root = [](const struct statx& stx) {
        return (stx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0 &&
               (stx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0;
    };
    return !mount_root(from_stx) && !mount_root(to_stx);
}

std::optional<KeptFile> Restorer::put_back(const Found& item,
                                           const std::filesystem::path& directory,
                                           const std::string& name, bool replace) {
    const std::string where = item.info.original.filename().string();
    const std::filesystem::path target = directory / name;
    const auto done = [&](std::filesystem::path trashed) {
        ++progress_.files_done;
        ++result_.files_done;
        report();
        const FileId was = trashed.empty() ? FileId{} : id_of(trashed);
        return KeptFile{.from = item.item,
                        .to = target,
                        .trashed = std::move(trashed),
                        .was = was,
                        .there = replace ? id_of(target) : FileId{}};
    };
    if (replace) {
        struct stat item_info{};
        struct stat target_info{};
        const bool have_both =
            lstat(item.item.c_str(), &item_info) == 0 && lstat(target.c_str(), &target_info) == 0;
        if (have_both && S_ISLNK(item_info.st_mode)) {
            struct stat dest_dir{};
            if (stat(directory.c_str(), &dest_dir) == 0 &&
                link_leads_to(item.item, directory, dest_dir, name, &target_info)) {
                result_.errors.push_back(
                    core::trf("{}: the link leads to what it would replace", where));
                return std::nullopt;
            }
        }
        if (have_both && item_info.st_dev == target_info.st_dev &&
            item_info.st_ino == target_info.st_ino) {
            if (!separate_hard_links(item.item, target)) {
                error(where, std::make_error_code(std::errc::file_exists));
                return std::nullopt;
            }
            if (unlink(item.item.c_str()) != 0) {
                error(where, last_error());
                return std::nullopt;
            }
            unlink(item.info_file.c_str());
            return done({});
        }
    }
    std::error_code moved;
    std::filesystem::path trashed;
    if (!replace) {
        moved = rename_new_at(AT_FDCWD, item.item, target);
    } else if (std::expected<std::filesystem::path, std::error_code> swapped =
                   replaced_.swap(item.item, target)) {
        trashed = std::move(*swapped);
    } else {
        moved = swapped.error();
    }
    if (moved == std::errc::cross_device_link) {
        result_.errors.push_back(
            core::trf("{}: its folder is on another disk now: not copied back", where));
        return std::nullopt;
    }
    if (moved) {
        error(where, moved);
        return std::nullopt;
    }
    if (trashed != item.item) {
        unlink(item.info_file.c_str());  // else the info is the replaced file's now
    }
    return done(std::move(trashed));
}

TransferResult Restorer::run() {
    struct Group {
        Found item;
        std::vector<Found> sidecars;
    };

    DirPins pins;
    std::vector<Group> groups;
    for (const std::string& name : request_.names) {
        const std::filesystem::path item{name};
        const std::filesystem::path trash_dir = item.parent_path().parent_path();
        if (!trashes_.contains(trash_dir)) {
            pins.pin(trash_dir);
        }
        Trashed& trash = trash_of(trash_dir);
        const std::expected<Found, std::string> found = trash.find(item);
        if (!found) {
            result_.errors.push_back(found.error());
            if (gone_(item)) {
                settle(item);
            }
            continue;
        }
        groups.push_back(
            {.item = *found, .sidecars = trash.sidecars(*found, request_.undo, strangers_)});
    }
    // A sidecar picked along with its photo goes with it.
    std::set<std::filesystem::path> following;
    for (const Group& group : groups) {
        for (const Found& sidecar : group.sidecars) {
            following.insert(sidecar.item);
        }
    }
    std::erase_if(groups,
                  [&following](const Group& group) { return following.contains(group.item.item); });
    for (const Group& group : groups) {
        pins.pin(group.item.info.original.parent_path());
        progress_.files_total += 1 + group.sidecars.size();
    }
    report();

    // What this restore has put back: a second version of a file never replaces the first. By
    // path, and by inode for a folder reached under two paths; restored folders cover everything
    // inside them too.
    std::set<std::filesystem::path> own_paths;
    std::set<std::pair<dev_t, ino_t>> own_files;
    std::set<std::filesystem::path> own_dirs;
    std::set<std::pair<dev_t, ino_t>> own_dir_files;
    const auto keep_own = [&](const std::filesystem::path& path, bool restored_dir = false) {
        own_paths.insert(path);
        if (restored_dir) {
            own_dirs.insert(path);
        }
        if (const std::optional<struct stat> info = status_of(path)) {
            own_files.emplace(info->st_dev, info->st_ino);
            if (restored_dir) {
                own_dir_files.emplace(info->st_dev, info->st_ino);
            }
        }
    };
    const auto is_own = [&](const std::filesystem::path& path, const struct stat& info) {
        return own_paths.contains(path) || own_files.contains({info.st_dev, info.st_ino});
    };
    const auto has_own_ancestor = [&](std::filesystem::path at) {
        while (!at.empty()) {
            if (own_dirs.contains(at)) {
                return true;
            }
            struct stat dir_info{};
            if (stat(at.c_str(), &dir_info) == 0 &&
                own_dir_files.contains({dir_info.st_dev, dir_info.st_ino})) {
                return true;
            }
            const std::filesystem::path parent = at.parent_path();
            if (parent == at) {
                break;
            }
            at = parent;
        }
        return false;
    };
    const auto in_own_dir = [&](const std::filesystem::path& dir) {
        if (own_dirs.empty()) {
            return false;
        }
        if (has_own_ancestor(dir)) {
            return true;
        }
        std::error_code ignored;
        const std::filesystem::path real = std::filesystem::canonical(dir, ignored);
        return !ignored && real != dir && has_own_ancestor(real);
    };

    // What each folder held before anything was put back there (TransferResult::strangers).
    struct Before {
        explicit Before(std::vector<std::string> listing) : names{std::move(listing)} {}

        std::vector<std::string> names;
        SidecarIndex sidecars{names};  // over names
    };

    std::map<std::filesystem::path, std::unique_ptr<const Before>> before;
    const std::string mounts = read_proc_file(request_.mount_table);
    for (const Group& group : groups) {
        if (transfer_stopped(token_, callbacks_)) {
            result_.cancelled = true;
            break;
        }
        const std::filesystem::path directory = group.item.info.original.parent_path();
        const std::string original = group.item.info.original.filename().string();
        progress_.current = original;
        // Checked before a folder is made: a restore that can only fail makes nothing.
        if (is_phone_path(mounts, directory)) {
            result_.errors.push_back(std::format("{}: {}", original, phone_read_only_text()));
            continue;
        }
        if (group.item.info.outside) {
            result_.errors.push_back(
                core::trf("{}: its trash entry points outside its disk: not restored", original));
            continue;
        }
        bool same = false;
        if (const std::error_code checked =
                same_mount(group.item.item.parent_path(), directory, same)) {
            error(original, checked);
            continue;
        }
        if (!same) {
            result_.errors.push_back(
                core::trf("{}: its folder is on another disk now: not copied back", original));
            continue;
        }
        std::vector<std::filesystem::path> created_dirs;
        const std::error_code made = make_folders(directory, &created_dirs);
        for (const std::filesystem::path& created : created_dirs) {
            keep_own(created);
        }
        if (made) {
            error(original, made);
            continue;
        }
        std::vector<std::string> sidecar_names;
        sidecar_names.reserve(group.sidecars.size());
        for (const Found& sidecar : group.sidecars) {
            sidecar_names.push_back(sidecar.info.original.filename().string());
        }
        std::string name = original;
        const std::optional<struct stat> main_there = status_of(directory / name);
        bool conflict = main_there.has_value();
        std::string conflict_name = name;
        bool sidecar_folder = false;
        bool own = main_there && is_own(directory / name, *main_there);
        for (const std::string& sidecar : sidecar_names) {
            const std::string as = sidecar_name(sidecar, original, name);
            if (const std::optional<struct stat> side_there = status_of(directory / as)) {
                conflict = true;
                own = own || is_own(directory / as, *side_there);
                if (!main_there && conflict_name == name) {
                    conflict_name = as;
                }
                if (S_ISDIR(side_there->st_mode)) {
                    sidecar_folder = true;
                    if (!main_there || !S_ISDIR(main_there->st_mode)) {
                        conflict_name = as;
                    }
                }
            }
        }
        if (conflict && !own) {
            own = in_own_dir(directory) || is_other_short_name(directory, name) ||
                  std::ranges::any_of(sidecar_names, [&](const std::string& sidecar) {
                      return is_other_short_name(directory, sidecar_name(sidecar, original, name));
                  });
        }
        bool replace = false;
        if (own) {
            name = free_name(directory, original, group.item.directory, sidecar_names);
        } else if (conflict) {
            const bool target_directory =
                (main_there && S_ISDIR(main_there->st_mode)) || sidecar_folder;
            const Resolution resolution =
                callbacks_.resolve ? callbacks_.resolve({.name = conflict_name,
                                                         .destination = directory,
                                                         .directory = group.item.directory,
                                                         .target_directory = target_directory,
                                                         .merge = false,
                                                         .kept = true})
                                   : Resolution::skip;
            if (resolution == Resolution::cancel) {
                result_.cancelled = true;
                break;
            }
            if (resolution == Resolution::skip) {
                continue;
            }
            if (resolution == Resolution::keep_both) {
                name = free_name(directory, original, group.item.directory, sidecar_names);
            } else if (group.item.directory || target_directory) {
                result_.errors.push_back(
                    core::trf("{}: a folder is not replaced; keep both or skip", conflict_name));
                continue;
            } else {
                replace = true;
            }
        }
        // What it has there already as a second link: nothing to keep, nothing to bring back.
        bool same_file = false;
        std::vector<KeptFile> files;
        const auto placed = [&](std::optional<KeptFile> file, bool taken) {
            if (file && taken && file->trashed.empty()) {
                same_file = true;
            } else if (file) {
                files.push_back(std::move(*file));
            }
            return file.has_value();
        };
        if (replace) {
            bool blocked_folder = false;
            for (const std::string& sidecar : sidecar_names) {
                const std::string as = sidecar_name(sidecar, original, name);
                if (const std::optional<struct stat> side_there = status_of(directory / as)) {
                    if (S_ISDIR(side_there->st_mode)) {
                        result_.errors.push_back(
                            core::trf("{}: a folder is not replaced; keep both or skip", as));
                        blocked_folder = true;
                        break;
                    }
                }
            }
            if (blocked_folder) {
                continue;
            }
        }
        const auto taken = [&](const std::string& as) {
            return replace && status_of(directory / as).has_value();
        };
        const bool main_taken = taken(name);
        std::unique_ptr<const Before>& there = before[directory];
        if (!there && group.item.regular) {
            std::error_code ignored;
            there = std::make_unique<const Before>(names_in(directory, ignored));
        }
        if (!placed(put_back(group.item, directory, name, replace), main_taken)) {
            continue;  // the photo stays: its sidecars stay with it
        }
        keep_own(directory / name, group.item.directory);
        settle(group.item.item);
        result_.placed.push_back(name);
        for (const Found& sidecar : group.sidecars) {
            const std::string to =
                sidecar_name(sidecar.info.original.filename().string(), original, name);
            const bool sidecar_taken = taken(to);
            if (placed(put_back(sidecar, directory, to, replace), sidecar_taken)) {
                keep_own(directory / to);
                settle(sidecar.item);
            } else if (request_.undo) {
                result_.left.push_back({.from = directory / to, .to = sidecar.item});
            }
        }
        result_.replaced += same_file ? 1 : 0;
        if (std::ranges::any_of(files,
                                [](const KeptFile& file) { return !file.trashed.empty(); })) {
            add_kept(result_, files);
            result_.brought_back.push_back(directory / name);
        } else if (!same_file) {
            result_.items.push_back({.from = group.item.item, .to = directory / name});
            for (const std::string& sidecar :
                 there ? there->sidecars.of(name) : std::vector<std::string>{}) {
                result_.strangers.push_back(directory / sidecar);
            }
        }
    }
    progress_.current.clear();
    report();
    return result_;
}

class Swapper {
public:
    Swapper(const TransferRequest& request, const core::CancelToken& token,
            const TransferCallbacks& callbacks)
        : token_{token},
          callbacks_{callbacks},
          kept_{request.kept},
          replaced_{request.trash, request.trash_top, request.mount_table},
          gone_{request.fstab} {}

    TransferResult run();

private:
    // A photo and its sidecars, together.
    using Files = std::span<const KeptFile>;

    void swap(Files files);
    // One file: true when it traded places, or had nothing to trade.
    bool swap_one(const KeptFile& file, Files sidecars);
    // The old files take free names next to those in their places, which stay.
    void keep_both(const KeptFile& file, Files sidecars);

    void settle(const KeptFile& file) { result_.settled.push_back(file.key()); }

    void error(const KeptFile& file, const std::error_code& code) {
        result_.errors.push_back(
            std::format("{}: {}", file.to.filename().string(), code.message()));
    }

    void report() {
        if (callbacks_.progress) {
            callbacks_.progress(progress_);
        }
    }

    const core::CancelToken& token_;
    const TransferCallbacks& callbacks_;
    Files kept_;
    ReplacedFiles replaced_;
    Gone gone_;
    std::vector<KeptFile> swapped_;              // of the photo at hand
    std::optional<std::filesystem::path> back_;  // its first file that came back
    bool both_{false};                           // it was kept with the one in its place
    TransferResult result_;
    TransferProgress progress_;
};

TransferResult Swapper::run() {
    progress_.files_total = kept_.size();
    report();
    DirPins pins;
    std::set<std::filesystem::path> pinned;
    for (const KeptFile& file : kept_) {
        for (const std::filesystem::path& entry : {file.to, file.trashed}) {
            // One folder holds its disk: pin_entry() skips a disk pinned already.
            if (!entry.empty() && pinned.insert(entry.parent_path()).second) {
                pins.pin_entry(entry.parent_path());
            }
        }
    }
    while (!kept_.empty() && !result_.cancelled) {
        if (transfer_stopped(token_, callbacks_)) {
            result_.cancelled = true;
            break;
        }
        const auto next = std::ranges::find(kept_ | std::views::drop(1), false, &KeptFile::sidecar);
        const Files files = kept_.first(static_cast<std::size_t>(next - kept_.begin()));
        kept_ = kept_.subspan(files.size());
        swap(files);
        progress_.files_done += files.size();
        report();
    }
    progress_.current.clear();
    report();
    return std::move(result_);
}

void Swapper::swap(Files files) {
    swapped_.clear();
    back_.reset();
    both_ = false;
    if (swap_one(files.front(), files.subspan(1)) && !both_) {
        for (const KeptFile& sidecar : files.subspan(1)) {
            if (result_.cancelled) {
                break;
            }
            swap_one(sidecar, {});
        }
    }
    if (back_) {
        result_.brought_back.push_back(std::move(*back_));
    }
    add_kept(result_, swapped_);
}

bool Swapper::swap_one(const KeptFile& file, Files sidecars) {
    const std::string name = file.to.filename().string();
    progress_.current = name;
    if (!file.trashed.empty()) {
        const InTrash found = find_replaced(file);
        if (found == InTrash::no_disk) {
            result_.errors.push_back(no_disk_text(file));
        }
        if (found == InTrash::gone) {
            ++result_.gone;
            settle(file);  // it stays, and its sidecars with it
            std::ranges::for_each(sidecars, [this](const KeptFile& sidecar) { settle(sidecar); });
        }
        if (found != InTrash::here) {
            return false;
        }
    }
    const std::optional<struct stat> there = status_of(file.to);
    if (!there && file.trashed.empty()) {
        if (!gone_(file.to)) {
            error(file, std::make_error_code(std::errc::no_such_file_or_directory));
            return false;
        }
        settle(file);
        return true;
    }
    if (there && !is_still(file.to, file.there)) {
        const Resolution resolution =
            callbacks_.resolve ? callbacks_.resolve({.name = name,
                                                     .destination = file.to.parent_path(),
                                                     .directory = false,
                                                     .target_directory = S_ISDIR(there->st_mode),
                                                     .merge = false,
                                                     .kept = true,
                                                     .leaves_empty = file.trashed.empty()})
                               : Resolution::skip;
        result_.cancelled = resolution == Resolution::cancel;
        if (resolution == Resolution::keep_both && !file.trashed.empty()) {
            keep_both(file, sidecars);
            return true;
        }
        if (resolution != Resolution::replace) {
            return false;
        }
    }
    const std::expected<std::filesystem::path, std::error_code> trashed =
        file.trashed.empty() ? replaced_.trash(file.to) : replaced_.swap(file.trashed, file.to);
    if (!trashed) {
        error(file, trashed.error());
        return false;
    }
    settle(file);
    ++result_.files_done;
    if (!file.trashed.empty() && !back_) {
        back_ = file.to;
    }
    // The new file had left already: there is nothing to swap this one with again.
    const bool left = trashed->empty() && file.there.inode != 0;
    if (!left) {
        swapped_.push_back({.from = file.from,
                            .to = file.to,
                            .trashed = *trashed,
                            .was = trashed->empty() ? FileId{} : id_of(*trashed),
                            .there = id_of(file.to)});
    }
    return true;
}

void Swapper::keep_both(const KeptFile& file, Files sidecars) {
    both_ = true;
    const std::filesystem::path folder = file.to.parent_path();
    const std::string name = file.to.filename().string();
    std::vector<const KeptFile*> along;
    std::vector<std::string> names;
    for (const KeptFile& sidecar : sidecars) {
        if (!sidecar.trashed.empty() && find_replaced(sidecar) == InTrash::here) {
            along.push_back(&sidecar);
            names.push_back(sidecar.to.filename().string());
        }
    }
    const std::string free = free_name(folder, name, false, names);
    if (const std::error_code failed = take_back(file, folder / free, false)) {
        error(file, failed);
        return;
    }
    back_ = folder / free;
    ++result_.files_done;
    settle(file);
    for (const KeptFile& sidecar : sidecars) {
        if (!std::ranges::contains(along, &sidecar)) {
            settle(sidecar);  // it stays with the photo it came with
        }
    }
    for (std::size_t i = 0; i < along.size(); ++i) {
        const std::filesystem::path place = folder / sidecar_name(names[i], name, free);
        if (const std::error_code failed = take_back(*along[i], place, false)) {
            error(*along[i], failed);
        } else {
            settle(*along[i]);
            ++result_.files_done;
        }
    }
}

}  // namespace

std::error_code rename_new_at(int at, const std::filesystem::path& from,
                              const std::filesystem::path& to) {
    if (renameat2(at, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    if (!no_rename_noreplace(errno)) {
        return last_error();
    }
    if (status_of(to)) {
        return std::make_error_code(std::errc::file_exists);
    }
    return renameat(at, from.c_str(), AT_FDCWD, to.c_str()) == 0 ? std::error_code{} : last_error();
}

std::expected<TrashDir, std::error_code> ready_home_trash(const std::filesystem::path& home) {
    std::error_code error = make_directories(home);
    for (const char* const part : {"files", "info"}) {
        if (!error) {
            error = make_directory(home / part);
        }
    }
    if (error) {
        return std::unexpected{error};
    }
    return TrashDir{.path = home, .relative_to = {}};
}

std::filesystem::path relative_base(const std::filesystem::path& trash) {
    const std::string name = trash.filename().string();
    if (name.starts_with(".Trash-")) {
        return trash.parent_path();
    }
    if (trash.parent_path().filename() == ".Trash") {
        return trash.parent_path().parent_path();
    }
    return trash.parent_path();
}

std::optional<TrashInfo> info_of(const std::filesystem::path& item) {
    const std::filesystem::path trash = item.parent_path().parent_path();
    const std::string file = item.filename().string() + std::string{kInfoSuffix};
    return parse_trash_info(core::read_text_file(trash / "info" / file, kMaxInfoBytes).text,
                            relative_base(trash));
}

std::expected<TrashSlot, std::error_code> take_slot(const TrashDir& trash,
                                                    const std::filesystem::path& original,
                                                    int& id) {
    std::filesystem::path written = original;
    if (!trash.relative_to.empty()) {
        // Relative to the top directory, as the specification prefers there.
        written = original.lexically_relative(trash.relative_to);
        if (written.empty() || *written.begin() == "..") {
            written = original;
        }
    }
    const std::string contents = trash_info(written, std::time(nullptr));
    std::string base = original.filename().string();
    for (;;) {
        const std::string candidate = trash_name(base, id);
        if (candidate.size() + kInfoSuffix.size() > NAME_MAX) {
            base = shorten_front(base, candidate.size() - base.size() + kInfoSuffix.size());
            if (base.empty()) {
                return std::unexpected{std::make_error_code(std::errc::filename_too_long)};
            }
            continue;
        }
        TrashSlot slot{.item = trash.path / "files" / candidate,
                       .info = trash.path / "info" / (candidate + std::string{kInfoSuffix})};
        const int fd = open(slot.info.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) {
                ++id;
                continue;
            }
            return std::unexpected{last_error()};
        }
        // Complete before the item moves: nobody reads an empty one.
        std::error_code error = write_all(fd, contents);
        if (close(fd) != 0 && !error) {
            error = last_error();
        }
        if (error) {
            unlink(slot.info.c_str());
            return std::unexpected{error};
        }
        return slot;
    }
}

void renew_deletion_date(const std::filesystem::path& info) {
    constexpr std::string_view kDate = "\nDeletionDate=";  // a line: a path may hold it too
    std::string text = core::read_text_file(info, kMaxInfoBytes).text;
    if (text.empty()) {
        return;
    }
    if (!text.ends_with('\n')) {
        text += '\n';
    }
    const std::size_t date = std::min(text.find(kDate), text.size() - 1) + 1;
    const std::string now = trash_info({}, std::time(nullptr));
    const std::size_t end = date < text.size() ? text.find('\n', date) + 1 : date;
    text.replace(date, end - date, now.substr(now.find(kDate) + 1));
    std::string pattern = (info.parent_path().parent_path() / "info.XXXXXX").string();
    const int fd = mkostemp(pattern.data(), O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    const bool written = !write_all(fd, text);
    if (close(fd) != 0 || !written || std::rename(pattern.c_str(), info.c_str()) != 0) {
        unlink(pattern.c_str());
    }
}

std::filesystem::path home_trash() {
    // NOLINTBEGIN(concurrency-mt-unsafe): read on the loop thread, before any setenv
    const char* const data = std::getenv("XDG_DATA_HOME");
    if (data != nullptr && *data == '/') {
        return std::filesystem::path{data} / "Trash";
    }
    const char* const home = std::getenv("HOME");
    // NOLINTEND(concurrency-mt-unsafe)
    if (home != nullptr && *home == '/') {
        return std::filesystem::path{home} / ".local/share/Trash";
    }
    return {};
}

std::filesystem::path mount_top(const std::filesystem::path& path) {
    std::error_code ignored;
    std::filesystem::path top = std::filesystem::canonical(path, ignored);
    if (top.empty()) {
        top = std::filesystem::absolute(path, ignored).lexically_normal();
    }
    struct stat here{};
    if (stat(top.c_str(), &here) != 0) {
        return top;
    }
    while (top.has_parent_path() && top.parent_path() != top) {
        struct stat above{};
        if (stat(top.parent_path().c_str(), &above) != 0 || above.st_dev != here.st_dev) {
            break;
        }
        top = top.parent_path();
    }
    return top;
}

std::optional<TrashDir> top_trash(const std::filesystem::path& topdir, uid_t uid,
                                  std::error_code& error) {
    // A folder of the user's, made when missing.
    const auto usable = [&error, uid](const std::filesystem::path& dir) {
        bool made = false;
        std::optional<struct stat> info = status_of(dir);
        if (!info) {
            if (mkdir(dir.c_str(), 0700) != 0) {
                error = last_error();
                return false;
            }
            made = true;
            info = status_of(dir);
        }
        if (!info || !S_ISDIR(info->st_mode) || info->st_uid != uid) {
            if (made) {
                rmdir(dir.c_str());  // a file system that ignores owners (FAT)
            }
            error = std::make_error_code(std::errc::permission_denied);
            return false;
        }
        return true;
    };
    const auto ready = [&error, &topdir](const std::filesystem::path& dir) {
        std::error_code made = make_directory(dir / "files");
        if (!made) {
            made = make_directory(dir / "info");
        }
        error = made;
        return made ? std::nullopt : std::optional<TrashDir>{{.path = dir, .relative_to = topdir}};
    };

    const std::filesystem::path shared = topdir / ".Trash";
    if (const std::optional<struct stat> info = status_of(shared);
        info && S_ISDIR(info->st_mode) && (info->st_mode & S_ISVTX) != 0) {
        const std::filesystem::path mine = shared / std::to_string(uid);
        if (usable(mine)) {
            return ready(mine);
        }
    }
    const std::filesystem::path mine = topdir / std::format(".Trash-{}", uid);
    if (usable(mine)) {
        return ready(mine);
    }
    return std::nullopt;
}

std::string escape_path(std::string_view path, bool keep_slash) {
    static constexpr std::string_view kDigits = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                c == '~' || (keep_slash && c == '/');
        if (unreserved) {
            out.push_back(c);
        } else {
            out.push_back('%');
            out.push_back(kDigits[byte >> 4U]);
            out.push_back(kDigits[byte & 0x0FU]);
        }
    }
    return out;
}

std::string trash_info(const std::filesystem::path& original, std::time_t when) {
    std::tm local{};
    localtime_r(&when, &local);
    std::array<char, 32> date{};
    std::strftime(date.data(), date.size(), "%Y-%m-%dT%H:%M:%S", &local);
    return std::format("[Trash Info]\nPath={}\nDeletionDate={}\n",
                       escape_path(original.string(), true), date.data());
}

std::string trash_name(std::string_view name, int id) {
    if (id == 1) {
        return std::string{name};
    }
    const std::size_t dot = name.find('.');
    if (dot == std::string_view::npos) {
        return std::format("{}.{}", name, id);
    }
    return std::format("{}.{}{}", name.substr(0, dot), id, name.substr(dot));
}

TransferResult run_trash(const TransferRequest& request, const core::CancelToken& token,
                         const TransferCallbacks& callbacks) {
    return Trasher{request, token, callbacks}.run();
}

const std::filesystem::path& trash_path() {
    static const std::filesystem::path kPath{"trash:///"};
    return kPath;
}

bool is_trash(const std::filesystem::path& path) { return path == trash_path(); }

bool is_trash_uri(std::string_view uri) noexcept {
    constexpr std::string_view scheme = "trash:";
    if (uri.size() < scheme.size() || uri.contains('\0')) {
        return false;
    }
    if (!core::equals_ascii_ignore_case(uri.substr(0, scheme.size()), scheme)) {
        return false;
    }
    uri.remove_prefix(scheme.size());
    if (uri.starts_with("//")) {
        uri.remove_prefix(2);
        const std::string_view host = uri.substr(0, uri.find_first_of("/?#"));
        return host.empty() || core::equals_ascii_ignore_case(host, "localhost");
    }
    return true;
}

std::vector<std::filesystem::path> mount_points(std::string_view mountinfo) {
    return parse_mount_points(mountinfo);
}

TrashSources TrashSources::from_environment() {
    return {.home = home_trash(), .tops = std::nullopt, .uid = geteuid()};
}

namespace {

std::optional<TrashSources>& sources_slot() {
    static std::optional<TrashSources> sources;
    return sources;
}

}  // namespace

void set_trash_sources(TrashSources sources) { sources_slot() = std::move(sources); }

void set_extra_trash_tops(std::vector<std::filesystem::path> tops) {
    std::optional<TrashSources>& sources = sources_slot();
    if (!sources) {
        sources = TrashSources::from_environment();
    }
    sources->extra_tops = std::move(tops);
}

const TrashSources& trash_sources() {
    std::optional<TrashSources>& sources = sources_slot();
    if (!sources) {
        sources = TrashSources::from_environment();
    }
    return *sources;
}

std::vector<TrashDir> existing_trashes(const TrashSources& sources) {
    std::vector<TrashDir> trashes;
    std::set<std::pair<dev_t, ino_t>> seen;
    const auto add = [&](const std::filesystem::path& dir, const std::filesystem::path& top) {
        const std::optional<struct stat> info = status_of(dir);
        if (!info || !seen.emplace(info->st_dev, info->st_ino).second) {
            return;
        }
        trashes.push_back({.path = dir, .relative_to = top});
    };
    const auto add_top = [&](const std::filesystem::path& top) {
        const std::filesystem::path shared = top / ".Trash";
        if (const std::optional<struct stat> info = status_of(shared);
            info && S_ISDIR(info->st_mode) && (info->st_mode & S_ISVTX) != 0) {
            const std::filesystem::path mine = shared / std::to_string(sources.uid);
            if (usable_trash(mine, sources.uid)) {
                add(mine, top);
            }
        }
        const std::filesystem::path mine = top / std::format(".Trash-{}", sources.uid);
        if (usable_trash(mine, sources.uid)) {
            add(mine, top);
        }
    };
    if (!sources.home.empty() && usable_trash(sources.home, sources.uid)) {
        add(sources.home, {});
    }
    const std::string mountinfo =
        sources.tops ? std::string{} : read_proc_file("/proc/self/mountinfo");
    const std::vector<std::filesystem::path> tops =
        sources.tops ? *sources.tops : parse_mount_points(mountinfo);
    for (const std::filesystem::path& top : tops) {
        add_top(top);
    }
    for (const std::filesystem::path& top : sources.extra_tops) {
        if (!top.is_absolute()) {
            continue;
        }
        if (!sources.tops) {
            const std::string type = mount_type_at(mountinfo, top);
            if (std::ranges::find(kNoTrashTypes, type) != kNoTrashTypes.end() ||
                is_remote_mount_type(type)) {
                continue;
            }
        }
        if (!real_dir_path(top)) {
            continue;
        }
        add_top(top);
    }
    return trashes;
}

std::optional<TrashInfo> parse_trash_info(std::string_view text,
                                          const std::filesystem::path& relative_to) {
    std::optional<std::string> path;
    std::string deleted;
    bool in_group = false;
    bool first = true;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.remove_suffix(1);
        }
        if (line.empty() || line.starts_with('#')) {
            continue;
        }
        if (line.starts_with('[')) {
            if (first && line != "[Trash Info]") {
                return std::nullopt;
            }
            in_group = line == "[Trash Info]";
            first = false;
            continue;
        }
        first = false;
        if (!in_group) {
            continue;
        }
        if (line.starts_with("Path=") && !path) {
            path = unescape(line.substr(5));
        } else if (line.starts_with("DeletionDate=") && deleted.empty()) {
            deleted = std::string{line.substr(13)};
        }
    }
    if (!path || path->empty()) {
        return std::nullopt;
    }
    std::filesystem::path original{*path};
    bool outside = false;
    if (original.is_relative()) {
        original = (relative_to / original).lexically_normal();
        outside = !strictly_under(original, relative_to.lexically_normal());
    }
    return TrashInfo{
        .original = original.lexically_normal(), .deleted = std::move(deleted), .outside = outside};
}

std::vector<TrashedItem> list_trash(const TrashSources& sources) {
    std::vector<TrashedItem> items;
    for (const TrashDir& trash : existing_trashes(sources)) {
        std::error_code ignored;
        for (Found& found : read_trash(trash.path, ignored)) {
            std::string name = found.info.original.filename().string();
            if (name.empty()) {
                continue;
            }
            items.push_back(
                {.name = std::move(name), .path = found.item, .info = std::move(found.info)});
        }
    }
    // The older keeps the name; the others take the first free numbered one.
    std::ranges::sort(items, [](const TrashedItem& a, const TrashedItem& b) {
        return std::tie(a.info.deleted, a.path) < std::tie(b.info.deleted, b.path);
    });
    std::unordered_set<std::string> taken;
    for (const TrashedItem& item : items) {
        taken.insert(item.name);
    }
    std::unordered_set<std::string> given;
    for (TrashedItem& item : items) {
        if (given.insert(item.name).second) {
            continue;
        }
        for (int id = 2;; ++id) {
            std::string candidate = trash_name(item.name, id);
            if (!taken.contains(candidate) && !given.contains(candidate)) {
                given.insert(candidate);
                item.name = std::move(candidate);
                break;
            }
        }
    }
    return items;
}

TransferResult run_swap(const TransferRequest& request, const core::CancelToken& token,
                        const TransferCallbacks& callbacks) {
    return Swapper{request, token, callbacks}.run();
}

TransferResult run_restore(const TransferRequest& request, const core::CancelToken& token,
                           const TransferCallbacks& callbacks) {
    return Restorer{request, token, callbacks}.run();
}

std::filesystem::path info_file_of(const std::filesystem::path& item) {
    return item.parent_path().parent_path() / "info" /
           (item.filename().string() + std::string{kInfoSuffix});
}

std::vector<std::expected<TrashedGroup, std::string>> trashed_groups(
    std::span<const std::filesystem::path> items) {
    std::map<std::filesystem::path, Trashed> trashes;
    std::vector<std::expected<TrashedGroup, std::string>> groups;
    groups.reserve(items.size());
    for (const std::filesystem::path& item : items) {
        const std::filesystem::path trash = item.parent_path().parent_path();
        Trashed& trashed = trashes.try_emplace(trash, trash).first->second;
        const std::expected<Found, std::string> found = trashed.find(item);
        if (!found) {
            groups.emplace_back(std::unexpected{found.error()});
            continue;
        }
        TrashedGroup group{.item = found->item, .info = found->info, .sidecars = {}};
        for (const Found& sidecar : trashed.sidecars(*found)) {
            group.sidecars.push_back(sidecar.item);
        }
        groups.emplace_back(std::move(group));
    }
    return groups;
}

void prune_directory_sizes(const std::filesystem::path& trash) {
    const std::filesystem::path sizes = trash / kSizes;
    if (!status_of(sizes)) {
        return;
    }
    add_directory_sizes(trash, {});
    if (const std::optional<struct stat> left = status_of(sizes); left && left->st_size == 0) {
        unlink(sizes.c_str());
    }
}

}  // namespace nordend::fs
