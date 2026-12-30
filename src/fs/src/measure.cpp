#include "nordend/fs/measure.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "names.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/fs/parallel_walk.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/search.hpp"
#include "nordend/fs/storage_kind.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::fs {
namespace {

// statfs's f_type for the file systems is_remote turns away (linux/magic.h and the file systems'
// own headers; written out here, as not every one is in linux/magic.h).
constexpr std::uint32_t kFuse = 0x65735546;
constexpr std::uint64_t kTellEvery = 256;  // entries between looks at the clock (progress)
constexpr std::array<std::uint32_t, 10> kRemote{
    0x6969,      // NFS
    0x517B,      // SMB (smbfs)
    0xFF534D42,  // CIFS
    0xFE534D42,  // SMB2
    0x01021997,  // 9P (v9fs)
    0x00C36400,  // Ceph
    0x5346414F,  // OpenAFS
    0x6B414653,  // kAFS
    0x73757245,  // Coda
    0x564C,      // NCP
};

}  // namespace

std::string mount_type_of(std::string_view mountinfo, dev_t device) {
    const std::string wanted = std::format("{}:{}", major(device), minor(device));
    while (!mountinfo.empty()) {
        const std::size_t end = mountinfo.find('\n');
        const std::string_view line = mountinfo.substr(0, end);
        mountinfo = end == std::string_view::npos ? std::string_view{} : mountinfo.substr(end + 1);
        // "36 35 98:0 /mnt1 /mnt2 rw,noatime master:1 - ext3 /dev/root rw"
        std::string_view rest = line;
        for (int skip = 0; skip < 2 && !rest.empty(); ++skip) {
            const std::size_t space = rest.find(' ');
            rest = space == std::string_view::npos ? std::string_view{} : rest.substr(space + 1);
        }
        if (rest.substr(0, rest.find(' ')) != wanted) {
            continue;
        }
        const std::size_t dash = line.find(" - ");
        if (dash == std::string_view::npos) {
            return {};
        }
        const std::string_view type = line.substr(dash + 3);
        return std::string{type.substr(0, type.find(' '))};
    }
    return {};
}

std::string mount_type_at(std::string_view mountinfo, const std::filesystem::path& path) {
    if (!path.is_absolute()) {
        return {};
    }
    std::filesystem::path normal = path.lexically_normal();
    if (normal.has_relative_path() && !normal.has_filename()) {
        normal = normal.parent_path();
    }
    const std::string& target = normal.native();
    std::size_t best_len = 0;
    std::string best_type;
    for (const MountEntry& entry : every_mount(mountinfo)) {
        std::filesystem::path point = entry.point.lexically_normal();
        if (point.has_relative_path() && !point.has_filename()) {
            point = point.parent_path();
        }
        const std::string& p = point.native();
        const bool holds =
            p == "/" || target == p ||
            (target.size() > p.size() && target.starts_with(p) && target[p.size()] == '/');
        if (holds && p.size() >= best_len) {
            best_len = p.size();
            best_type = entry.type;
        }
    }
    return best_type;
}

bool is_network_fs_type(std::string_view type) {
    static constexpr std::array<std::string_view, 33> kNetworkTypes{
        "nfs",
        "nfs4",
        "cifs",
        "smb3",
        "smbfs",
        "ncpfs",
        "9p",
        "afs",
        "ceph",
        "coda",
        "davfs",
        "glusterfs",
        "lustre",
        "orangefs",
        "pvfs2",
        "fuse.afpfs",
        "fuse.ceph",
        "fuse.curlftpfs",
        "fuse.davfs",
        "fuse.davfs2",
        "fuse.ftpfs",
        "fuse.gcsfuse",
        "fuse.glusterfs",
        "fuse.google-drive-ocamlfuse",
        "fuse.gvfsd-fuse",
        "fuse.kio-fuse",
        "fuse.onedrive",
        "fuse.rclone",
        "fuse.s3fs",
        "fuse.s3ql",
        "fuse.sftp",
        "fuse.smbnetfs",
        "fuse.sshfs",
    };
    return std::ranges::find(kNetworkTypes, type) != kNetworkTypes.end();
}

bool takes_copies_only(std::string_view mount_type) {
    static constexpr std::array<std::string_view, 7> kTypes{
        "fuse.gvfsd-fuse",   "fuse.kio-fuse",      "fuse.mtpfs",    "fuse.jmtpfs",
        "fuse.simple-mtpfs", "fuse.aft-mtp-mount", "fuse.gphotofs",
    };
    return std::ranges::find(kTypes, mount_type) != kTypes.end();
}

bool takes_copies_only(dev_t device) {
    return takes_copies_only(mount_type_of(read_proc_file("/proc/self/mountinfo"), device));
}

namespace {

constexpr std::array<std::string_view, 6> kStandalonePhoneMounts{
    "fuse.mtpfs",         "fuse.jmtpfs",   "fuse.simple-mtpfs",
    "fuse.aft-mtp-mount", "fuse.gphotofs", "fuse.ifuse",
};

bool is_standalone_phone_mount(std::string_view type) {
    return std::ranges::find(kStandalonePhoneMounts, type) != kStandalonePhoneMounts.end();
}

bool is_phone_capable_mount(std::string_view type) {
    return is_standalone_phone_mount(type) || type == "fuse.gvfsd-fuse" || type == "fuse.kio-fuse";
}

struct NormalizedMount {
    std::string point;
    std::string type;
};

std::string normalize_path_text(const std::filesystem::path& path) {
    std::filesystem::path normal = path.lexically_normal();
    if (normal.has_relative_path() && !normal.has_filename()) {
        normal = normal.parent_path();
    }
    return normal.native();
}

const NormalizedMount* deepest_mount(std::span<const NormalizedMount> mounts,
                                     std::string_view target) {
    const NormalizedMount* best = nullptr;
    std::size_t best_len = 0;
    for (const NormalizedMount& entry : mounts) {
        const std::string& p = entry.point;
        const bool holds =
            p == "/" || target == p ||
            (target.size() > p.size() && target.starts_with(p) && target[p.size()] == '/');
        if (holds && p.size() >= best_len) {
            best_len = p.size();
            best = &entry;
        }
    }
    return best;
}

std::string_view first_component_under(std::string_view point, std::string_view target) {
    if (target.size() <= point.size()) {
        return {};
    }
    const std::size_t start = point == "/" ? 1 : point.size() + 1;
    if (start >= target.size()) {
        return {};
    }
    const std::string_view rest = target.substr(start);
    return rest.substr(0, rest.find('/'));
}

bool matches_phone_mount(const NormalizedMount* mount, std::string_view target) {
    if (mount == nullptr) {
        return false;
    }
    if (is_standalone_phone_mount(mount->type)) {
        return true;
    }
    if (mount->type == "fuse.gvfsd-fuse") {
        // gvfs mounts are named "<type>:<key>=<val>,..." (g_mount_spec_to_string).
        const std::string_view first = first_component_under(mount->point, target);
        return first.starts_with("mtp:") || first.starts_with("gphoto2:") ||
               first.starts_with("afc:");
    }
    if (mount->type == "fuse.kio-fuse") {
        const std::string_view first = first_component_under(mount->point, target);
        return first == "camera" || first == "mtp";
    }
    return false;
}

bool matches_phone_root(const NormalizedMount* mount, std::string_view target) {
    if (mount == nullptr) {
        return false;
    }
    if (is_standalone_phone_mount(mount->type)) {
        return target == mount->point;
    }
    if (mount->type == "fuse.gvfsd-fuse") {
        const std::string_view first = first_component_under(mount->point, target);
        if (!first.starts_with("mtp:") && !first.starts_with("gphoto2:") &&
            !first.starts_with("afc:")) {
            return false;
        }
        const std::size_t expected =
            (mount->point == "/" ? 1U : mount->point.size() + 1U) + first.size();
        return target.size() == expected;
    }
    if (mount->type == "fuse.kio-fuse") {
        const std::string_view first = first_component_under(mount->point, target);
        if (first != "camera" && first != "mtp") {
            return false;
        }
        const std::size_t expected =
            (mount->point == "/" ? 1U : mount->point.size() + 1U) + first.size();
        return target.size() == expected;
    }
    return false;
}

bool has_phone_mount_hint(std::string_view mountinfo) {
    return mountinfo.contains("fuse.gvfsd-fuse") || mountinfo.contains("fuse.kio-fuse") ||
           std::ranges::any_of(kStandalonePhoneMounts,
                               [&](std::string_view type) { return mountinfo.contains(type); });
}

bool is_fast_local_mount(std::string_view type, std::string_view target) {
    if (target.empty() || target.front() != '/' || target.contains("://") ||
        target == "/run/media" || target.starts_with("/run/media/") || target == "/media" ||
        target.starts_with("/media/") || type.empty()) {
        return false;
    }
    return !is_remote_mount_type(type) && !is_removable_fs_type(type) && type != "autofs" &&
           type != "fuse" && type != "fuseblk" && !type.starts_with("fuse.");
}

bool is_fast_local_mount(const NormalizedMount* mount, std::string_view target) {
    return mount != nullptr && is_fast_local_mount(mount->type, target);
}

// Resolves local symlinks in path without lstat'ing across network or FUSE mounts. When
// fast_local_only is true, uses readlink alone and rejects any component landing outside fixed
// non-FUSE local mounts. Returns empty on symlink loop, rejected mount, or unreadable link.
std::string resolve_local_path(std::span<const NormalizedMount> mounts,
                               const std::filesystem::path& path, bool follow_last,
                               bool fast_local_only = false) {
    constexpr int kMaxLinkSteps = 40;
    constexpr std::size_t kMaxPending = 4096;
    const auto push_parts = [](std::vector<std::string>& pending, const std::filesystem::path& p) {
        std::vector<std::string> parts;
        for (const std::filesystem::path& part : p) {
            const std::string text = part.string();
            if (!text.empty() && text != "/" && text != ".") {
                parts.push_back(text);
            }
        }
        if (pending.size() + parts.size() > kMaxPending) {
            return false;
        }
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            pending.push_back(std::move(*it));
        }
        return true;
    };

    std::filesystem::path cur{"/"};
    std::vector<std::string> pending;
    if (!push_parts(pending, path)) {
        return {};
    }
    int steps = 0;
    bool missing = false;
    std::array<char, 4096> link_buf{};
    while (!pending.empty()) {
        std::string part = std::move(pending.back());
        pending.pop_back();
        if (part == "..") {
            cur = cur.parent_path();
            missing = false;
            if (fast_local_only &&
                !is_fast_local_mount(deepest_mount(mounts, cur.native()), cur.native())) {
                return {};
            }
            continue;
        }
        const std::filesystem::path parent = cur;
        cur /= part;
        const NormalizedMount* const mount = deepest_mount(mounts, cur.native());
        if (fast_local_only && !is_fast_local_mount(mount, cur.native())) {
            return {};
        }
        if (missing || (!follow_last && pending.empty())) {
            continue;
        }
        std::filesystem::path target;
        if (fast_local_only) {
            const ssize_t length = ::readlink(cur.c_str(), link_buf.data(), link_buf.size());
            if (length < 0) {
                if (errno != EINVAL) {
                    missing = true;
                }
                continue;
            }
            if (static_cast<std::size_t>(length) >= link_buf.size()) {
                return {};
            }
            target = std::string_view{link_buf.data(), static_cast<std::size_t>(length)};
        } else {
            if (mount != nullptr && is_remote_mount_type(mount->type)) {
                continue;  // never lstat across a network or FUSE mount
            }
            struct stat info{};
            if (::lstat(cur.c_str(), &info) != 0) {
                missing = true;
                continue;
            }
            if (!S_ISLNK(info.st_mode)) {
                continue;
            }
            std::error_code error;
            target = std::filesystem::read_symlink(cur, error);
            if (error) {
                return {};
            }
        }
        if (target.empty() || ++steps > kMaxLinkSteps) {
            return {};
        }
        cur = target.is_absolute() ? std::filesystem::path{"/"} : parent;
        if (!push_parts(pending, target)) {
            return {};
        }
    }
    std::string result = normalize_path_text(cur);
    if (fast_local_only && !is_fast_local_mount(deepest_mount(mounts, result), result)) {
        return {};
    }
    return result;
}

}  // namespace

bool is_phone_path(std::string_view mountinfo, const std::filesystem::path& path,
                   bool follow_last) {
    if (!path.is_absolute() || !has_phone_mount_hint(mountinfo)) {
        return false;
    }
    std::vector<NormalizedMount> mounts;
    bool any_phone_mount = false;
    for (MountEntry& entry : every_mount(mountinfo)) {
        any_phone_mount = any_phone_mount || is_phone_capable_mount(entry.type);
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    if (!any_phone_mount) {
        return false;
    }

    const bool has_dotdot =
        std::ranges::any_of(path, [](const std::filesystem::path& part) { return part == ".."; });
    if (!has_dotdot) {
        const std::string direct = normalize_path_text(path);
        if (matches_phone_mount(deepest_mount(mounts, direct), direct)) {
            return true;
        }
    }

    const std::string resolved = resolve_local_path(mounts, path, follow_last);
    return !resolved.empty() && matches_phone_mount(deepest_mount(mounts, resolved), resolved);
}

std::filesystem::path resolve_local_path(std::string_view mountinfo,
                                         const std::filesystem::path& path, bool follow_last) {
    if (!path.is_absolute()) {
        return {};
    }
    std::vector<NormalizedMount> mounts;
    for (MountEntry& entry : every_mount(mountinfo)) {
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    const std::string resolved = resolve_local_path(mounts, path, follow_last);
    return resolved.empty() ? std::filesystem::path{} : std::filesystem::path{resolved};
}

bool is_fast_local_path(std::string_view mountinfo, const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path.native().contains("://") || is_trash(path) ||
        is_search(path)) {
        return false;
    }
    const std::string target = normalize_path_text(path);
    return is_fast_local_mount(mount_type_at(mountinfo, target), target);
}

std::filesystem::path resolve_fast_local_path(std::string_view mountinfo,
                                              const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path.native().contains("://") || is_trash(path) ||
        is_search(path)) {
        return {};
    }
    std::vector<NormalizedMount> mounts;
    for (MountEntry& entry : every_mount(mountinfo)) {
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    if (mounts.empty()) {
        return {};
    }
    const std::string resolved = resolve_local_path(mounts, path, true, true);
    return resolved.empty() ? std::filesystem::path{} : std::filesystem::path{resolved};
}

bool is_phone_root(std::string_view mountinfo, const std::filesystem::path& path) {
    if (!path.is_absolute() || !has_phone_mount_hint(mountinfo)) {
        return false;
    }
    std::vector<NormalizedMount> mounts;
    bool any_phone_mount = false;
    for (MountEntry& entry : every_mount(mountinfo)) {
        any_phone_mount = any_phone_mount || is_phone_capable_mount(entry.type);
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    if (!any_phone_mount) {
        return false;
    }
    const std::string resolved = resolve_local_path(mounts, path, true);
    return !resolved.empty() && matches_phone_root(deepest_mount(mounts, resolved), resolved);
}

bool is_phone_mount_root(std::string_view mountinfo, const std::filesystem::path& folder) {
    if (!folder.is_absolute() ||
        (!mountinfo.contains("fuse.gvfsd-fuse") && !mountinfo.contains("fuse.kio-fuse"))) {
        return false;
    }
    std::vector<NormalizedMount> mounts;
    bool any_multi = false;
    for (MountEntry& entry : every_mount(mountinfo)) {
        any_multi = any_multi || entry.type == "fuse.gvfsd-fuse" || entry.type == "fuse.kio-fuse";
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    if (!any_multi) {
        return false;
    }
    const std::string resolved = resolve_local_path(mounts, folder, true);
    if (resolved.empty()) {
        return false;
    }
    const NormalizedMount* const mount = deepest_mount(mounts, resolved);
    return mount != nullptr && mount->point == resolved &&
           (mount->type == "fuse.gvfsd-fuse" || mount->type == "fuse.kio-fuse");
}

std::string phone_read_only_text() {
    return core::tr("Nordend only copies files from a phone or camera: nothing was changed there");
}

namespace {

struct GvfsMatch {
    std::string mount_point;
    std::string type;
    std::string remote_path;
    bool has_params{false};
};

// Reads the kernel path of an open descriptor without touching the mount.
std::string path_of_fd(int fd) {
    if (fd < 0) {
        return {};
    }
    const std::string link = std::format("/proc/self/fd/{}", fd);
    std::string path(256, '\0');
    for (;;) {
        const ssize_t length = ::readlink(link.c_str(), path.data(), path.size());
        if (length < 0) {
            return {};
        }
        if (static_cast<std::size_t>(length) < path.size()) {
            path.resize(static_cast<std::size_t>(length));
            return path;
        }
        if (path.size() >= (std::size_t{1} << 20U)) {
            return {};
        }
        path.resize(path.size() * 2);
    }
}

enum class Links : std::uint8_t { kept, followed_but_last, followed };

GvfsMatch match_gvfs_share(std::string_view mountinfo, const std::filesystem::path& path,
                           Links links) {
    if (!path.is_absolute() || !mountinfo.contains("fuse.gvfsd-fuse")) {
        return {};
    }
    std::vector<NormalizedMount> mounts;
    bool has_gvfs = false;
    for (MountEntry& entry : every_mount(mountinfo)) {
        has_gvfs = has_gvfs || entry.type == "fuse.gvfsd-fuse";
        mounts.push_back(
            {.point = normalize_path_text(entry.point), .type = std::move(entry.type)});
    }
    if (!has_gvfs) {
        return {};
    }
    const std::string resolved = links == Links::kept
                                     ? normalize_path_text(path)
                                     : resolve_local_path(mounts, path, links == Links::followed);
    if (resolved.empty()) {
        return {};
    }
    const NormalizedMount* const mount = deepest_mount(mounts, resolved);
    if (mount == nullptr || mount->type != "fuse.gvfsd-fuse") {
        return {};
    }
    const std::string_view first = first_component_under(mount->point, resolved);
    const std::size_t colon = first.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return {};
    }
    const std::size_t share_start = mount->point == "/" ? 1 : mount->point.size() + 1;
    const std::size_t rel_start = share_start + first.size();
    std::string remote;
    if (resolved.size() > rel_start) {
        const std::string_view rel = std::string_view{resolved}.substr(rel_start);
        if (!rel.starts_with('/')) {
            return {};
        }
        remote = std::string{rel};
    }
    return {
        .mount_point = (std::filesystem::path{mount->point} / first).native(),
        .type = std::string{first.substr(0, colon)},
        .remote_path = std::move(remote),
        .has_params = colon + 1 < first.size(),
    };
}

}  // namespace

GvfsDavTarget gvfs_dav_target(std::string_view mountinfo, const std::filesystem::path& path) {
    GvfsMatch hit = match_gvfs_share(mountinfo, path, Links::followed_but_last);
    if ((hit.type != "dav" && hit.type != "davs") || hit.remote_path.empty()) {
        return {};
    }
    return {
        .mount_point = std::move(hit.mount_point),
        .remote_path = std::move(hit.remote_path),
    };
}

bool gvfs_invents_execute(int fd, std::string_view mountinfo) {
    if (fd < 0 || !mountinfo.contains("fuse.gvfsd-fuse")) {
        return false;
    }
    const std::string path = path_of_fd(fd);
    if (path.empty()) {
        return false;
    }
    const GvfsMatch hit = match_gvfs_share(mountinfo, path, Links::kept);
    if (!hit.has_params) {
        return false;
    }
    static constexpr std::array<std::string_view, 8> kTypes{
        "dav", "davs", "dav+sd", "davs+sd", "smb-share", "ftp", "ftps", "ftpis",
    };
    return std::ranges::find(kTypes, hit.type) != kTypes.end();
}

bool is_gvfs_share_path(std::string_view mountinfo, const std::filesystem::path& path) {
    const GvfsMatch hit = match_gvfs_share(mountinfo, path, Links::followed);
    static constexpr std::array<std::string_view, 9> kTypes{
        "dav", "davs", "dav+sd", "davs+sd", "smb-share", "sftp", "ftp", "ftps", "ftpis",
    };
    return hit.has_params && std::ranges::find(kTypes, hit.type) != kTypes.end();
}

namespace {

CutListingLimits& cut_listing_limits() {
    static CutListingLimits limits;
    return limits;
}

}  // namespace

void set_cut_listing_limits(CutListingLimits limits) { cut_listing_limits() = std::move(limits); }

std::error_code cut_listing(std::chrono::steady_clock::time_point started,
                            const std::filesystem::path& folder) {
    const CutListingLimits& limits = cut_listing_limits();
    if (std::chrono::steady_clock::now() - started < limits.after ||
        !is_gvfs_share_path(read_proc_file(limits.mount_table), folder)) {
        return {};
    }
    return std::make_error_code(std::errc::timed_out);
}

std::error_code cut_listing(std::chrono::steady_clock::time_point started, int folder) {
    if (std::chrono::steady_clock::now() - started < cut_listing_limits().after) {
        return {};
    }
    return cut_listing(started, path_of_fd(folder));
}

bool is_removable_fs_type(std::string_view type) {
    static constexpr std::array<std::string_view, 6> kRemovableTypes{
        "fuse.gphotofs", "fuse.ifuse",  "fuse.jmtpfs",
        "fuse.mtpfs",    "fuse.obexfs", "fuse.simple-mtpfs",
    };
    return std::ranges::find(kRemovableTypes, type) != kRemovableTypes.end();
}

bool is_remote_type(std::int64_t magic, std::string_view mount_type) {
    if (!mount_type.empty() && is_network_fs_type(mount_type)) {
        return true;
    }
    const auto type = static_cast<std::uint32_t>(magic);
    if (type == kFuse) {
        return mount_type != "fuseblk";
    }
    return std::ranges::find(kRemote, type) != kRemote.end();
}

bool is_remote_mount_type(std::string_view mount_type) {
    if (mount_type.empty() || mount_type == "fuseblk") {
        return false;
    }
    if (mount_type == "fuse" || mount_type.starts_with("fuse.")) {
        return true;
    }
    return is_network_fs_type(mount_type);
}

bool is_remote(const std::filesystem::path& path) {
    struct statfs info{};
    if (::statfs(path.c_str(), &info) != 0) {
        return false;  // nothing to walk anyway
    }
    std::string mount_type;
    if (std::cmp_equal(static_cast<std::uint32_t>(info.f_type), kFuse)) {
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) {
            mount_type = mount_type_of(read_proc_file("/proc/self/mountinfo"), st.st_dev);
        }
    }
    return is_remote_type(static_cast<std::int64_t>(info.f_type), mount_type);
}

Measurer::Measurer(const MeasureOptions& options, const core::CancelToken& token, Progress progress)
    : options_{options},
      token_{token},
      progress_{std::move(progress)},
      told_{std::chrono::steady_clock::now()} {}

void Measurer::add(const std::filesystem::path& path) {
    if (token_.cancelled()) {
        tally_.cancelled = true;
        return;
    }
    if (options_.skip_remote) {
        if (!options_.mount_table.empty()) {
            const std::string table = read_proc_file(options_.mount_table);
            if (is_phone_path(table, path) || is_remote_mount_type(mount_type_at(table, path))) {
                tally_.remote = true;
                return;
            }
        }
        if (is_remote(path)) {
            tally_.remote = true;
            return;
        }
    }
    struct stat root_info{};
    if (::fstatat(AT_FDCWD, path.c_str(), &root_info,
                  options_.follow_root ? 0 : AT_SYMLINK_NOFOLLOW) != 0) {
        return;
    }
    if (S_ISREG(root_info.st_mode)) {
        ++tally_.files;
        if (root_info.st_nlink <= 1 || linked_.emplace(root_info.st_dev, root_info.st_ino).second) {
            tally_.bytes += static_cast<std::uint64_t>(root_info.st_size);
        }
        return;
    }
    if (!S_ISDIR(root_info.st_mode)) {
        ++tally_.others;
        return;
    }
    ++tally_.folders;
    if (options_.max_depth == 0) {
        ++tally_.not_entered;
        return;
    }
    const int raw_root = ::open(
        path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (options_.follow_root ? 0 : O_NOFOLLOW));
    if (raw_root < 0) {
        ++tally_.unreadable;
        return;
    }
    OwnedFd root_fd{raw_root};
    struct stat opened_stat{};
    if (::fstat(root_fd.get(), &opened_stat) != 0) {
        ++tally_.unreadable;
        return;
    }

    struct LinkedFile {
        dev_t dev{0};
        ino_t ino{0};
        std::uint64_t size{0};
    };

    struct MeasureWorker final : WalkThread {
        std::uint64_t files{0};
        std::uint64_t folders{0};
        std::uint64_t others{0};
        std::uint64_t bytes{0};
        std::uint64_t unreadable{0};
        std::uint64_t not_entered{0};
        std::uint64_t since_report{0};
        std::vector<LinkedFile> links;
    };

    class MeasureVisitor final : public TreeWalkVisitor {
    public:
        MeasureVisitor(const MeasureOptions& options, const core::CancelToken& token,
                       const Progress& progress, dev_t root_dev, Tally& tally,
                       std::set<std::pair<dev_t, ino_t>>& linked,
                       std::chrono::steady_clock::time_point& told)
            : options_{options},
              progress_{progress},
              root_dev_{root_dev},
              tally_{tally},
              linked_{linked},
              told_{told},
              walk_{*this, token, {.depth = options.max_depth, .threads = WalkThreads::per_core}} {}

        void run(OwnedFd root_fd, const struct stat& root_stat) {
            MeasureWorker main_worker;
            // The root folder itself is already in tally_.folders (entry #1).
            main_worker.since_report = tally_.entries() % kTellEvery;
            (void)walk_.reserve_item();
            auto pinned =
                std::make_shared<const OpenFolder>(std::move(root_fd), root_stat, nullptr);
            walk_.schedule(
                main_worker,
                {.parent = std::move(pinned), .name = ".", .baseline = root_stat, .depth = 0});
            walk_.drain(main_worker);
            walk_.finish();

            flush(main_worker, false);
            for (const std::unique_ptr<WalkThread>& helper : walk_.helper_threads()) {
                flush(static_cast<MeasureWorker&>(*helper), false);
            }
        }

        std::unique_ptr<WalkThread> start_thread() override {
            return std::make_unique<MeasureWorker>();
        }

        void visit(WalkThread& thread, const FolderTask& listed,
                   const std::shared_ptr<const OpenFolder>& folder, std::string_view name,
                   const struct stat& value) override {
            auto& worker = static_cast<MeasureWorker&>(thread);
            (void)walk_.reserve_item();
            if (S_ISREG(value.st_mode)) {
                ++worker.files;
                const auto size = static_cast<std::uint64_t>(value.st_size);
                if (value.st_nlink <= 1) {
                    worker.bytes += size;
                } else {
                    worker.links.push_back(
                        {.dev = value.st_dev, .ino = value.st_ino, .size = size});
                }
            } else if (S_ISDIR(value.st_mode)) {
                ++worker.folders;
                const std::size_t next_depth = listed.depth + 1;
                if ((options_.one_file_system && value.st_dev != root_dev_) ||
                    next_depth >= options_.max_depth) {
                    ++worker.not_entered;
                } else {
                    walk_.schedule(worker, {.parent = folder,
                                            .name = std::string{name},
                                            .baseline = value,
                                            .depth = next_depth});
                }
            } else {
                ++worker.others;
            }
            if (++worker.since_report >= kTellEvery) {
                flush(worker, true);
            }
        }

        void failed(WalkThread& thread, const FolderTask* task, int /*err*/) override {
            if (task != nullptr) {
                ++static_cast<MeasureWorker&>(thread).unreadable;
            }
        }

        void idle(WalkThread& thread) override { flush(static_cast<MeasureWorker&>(thread), true); }

    private:
        void flush(MeasureWorker& worker, bool notify) {
            const std::scoped_lock lock{mutex_};
            tally_.files += std::exchange(worker.files, 0);
            tally_.folders += std::exchange(worker.folders, 0);
            tally_.others += std::exchange(worker.others, 0);
            tally_.bytes += std::exchange(worker.bytes, 0);
            tally_.unreadable += std::exchange(worker.unreadable, 0);
            tally_.not_entered += std::exchange(worker.not_entered, 0);
            for (const LinkedFile& link : worker.links) {
                if (linked_.emplace(link.dev, link.ino).second) {
                    tally_.bytes += link.size;
                }
            }
            worker.links.clear();
            worker.since_report = 0;
            if (!notify || !progress_) {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - told_ < options_.progress_interval) {
                return;
            }
            told_ = now;
            progress_(tally_);
        }

        const MeasureOptions& options_;
        const Progress& progress_;
        dev_t root_dev_{0};
        Tally& tally_;
        std::set<std::pair<dev_t, ino_t>>& linked_;
        std::chrono::steady_clock::time_point& told_;
        std::mutex mutex_;
        ParallelTreeWalk walk_;
    };

    MeasureVisitor visitor{options_, token_, progress_, opened_stat.st_dev, tally_, linked_, told_};
    visitor.run(std::move(root_fd), opened_stat);
    if (token_.cancelled()) {
        tally_.cancelled = true;
    }
}

Tally measure(const std::filesystem::path& path, const MeasureOptions& options,
              const core::CancelToken& token, const Measurer::Progress& progress) {
    Measurer measurer{options, token, progress};
    measurer.add(path);
    return measurer.tally();
}

}  // namespace nordend::fs
