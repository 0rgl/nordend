#include "nordend/fs/measure.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/fs/parallel_walk.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/storage_kind.hpp"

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
    static constexpr std::array<std::string_view, 32> kNetworkTypes{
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
    if (options_.skip_remote && is_remote(path)) {
        tally_.remote = true;
        return;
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
