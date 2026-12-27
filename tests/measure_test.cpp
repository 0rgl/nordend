#include "nordend/fs/measure.hpp"

#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <doctest/doctest.h>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/storage_kind.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::fs::MeasureOptions;
using nordend::fs::Measurer;
using nordend::fs::Tally;
using nordend::test::TempDir;
namespace fs = std::filesystem;

TEST_CASE("measure adds up a tree: files, folders, links, a hard link once") {
    const TempDir dir;
    const fs::path root = dir.path / "Trip";
    fs::create_directories(root / "Day 1" / "raw");
    dir.write("Trip/notes.txt", "12345");
    dir.write("Trip/Day 1/P1.ORF", std::string(1000, 'x'));
    dir.write("Trip/Day 1/raw/P2.ORF", std::string(300, 'y'));
    fs::create_hard_link(root / "Day 1" / "P1.ORF", root / "P1 again.ORF");
    fs::create_symlink(root / "Day 1", root / "link to day");  // not followed
    fs::create_symlink("missing", root / "dangling");

    const Tally tally = nordend::fs::measure(root, {}, CancelToken{});
    CHECK(tally.files == 4);
    CHECK(tally.folders == 3);  // Trip, Day 1, raw
    CHECK(tally.others == 2);
    CHECK(tally.entries() == 9);
    CHECK(tally.bytes == 5 + 1000 + 300);
    CHECK(tally.complete());
}

TEST_CASE("measure follows a link given as the root, never one inside") {
    const TempDir dir;
    fs::create_directories(dir.path / "real");
    dir.write("real/a", "abc");
    fs::create_directory_symlink(dir.path / "real", dir.path / "link");

    const Tally followed = nordend::fs::measure(dir.path / "link", {}, CancelToken{});
    CHECK(followed.folders == 1);
    CHECK(followed.files == 1);
    CHECK(followed.bytes == 3);

    MeasureOptions options;
    options.follow_root = false;
    const Tally link = nordend::fs::measure(dir.path / "link", options, CancelToken{});
    CHECK(link.others == 1);
    CHECK(link.entries() == 1);
    CHECK(link.bytes == 0);
}

TEST_CASE("measure of a file, and of nothing") {
    const TempDir dir;
    const Tally file = nordend::fs::measure(dir.write("one", "1234"), {}, CancelToken{});
    CHECK(file.files == 1);
    CHECK(file.bytes == 4);
    const Tally missing = nordend::fs::measure(dir.path / "missing", {}, CancelToken{});
    CHECK(missing.entries() == 0);
}

TEST_CASE("measure stops at max_depth and says so") {
    const TempDir dir;
    fs::create_directories(dir.path / "a" / "b" / "c");
    dir.write("a/b/c/deep", "123");
    dir.write("a/top", "1");
    MeasureOptions options;
    options.max_depth = 2;  // a (0), b (1) entered; c (2) counted, not entered
    const Tally tally = nordend::fs::measure(dir.path / "a", options, CancelToken{});
    CHECK(tally.folders == 3);
    CHECK(tally.files == 1);
    CHECK(tally.bytes == 1);
    CHECK(tally.not_entered == 1);
    CHECK_FALSE(tally.complete());
}

TEST_CASE("measure counts a folder it cannot read as unreadable") {
    if (geteuid() == 0) {
        return;  // root reads everything
    }
    const TempDir dir;
    fs::create_directories(dir.path / "a" / "closed");
    dir.write("a/closed/inside", "123");
    fs::permissions(dir.path / "a" / "closed", fs::perms::none);
    const Tally tally = nordend::fs::measure(dir.path / "a", {}, CancelToken{});
    fs::permissions(dir.path / "a" / "closed", fs::perms::owner_all);
    CHECK(tally.folders == 2);
    CHECK(tally.files == 0);
    CHECK(tally.unreadable == 1);
    CHECK_FALSE(tally.complete());
}

TEST_CASE("measure stops when cancelled and tells its progress on the way") {
    const TempDir dir;
    for (int i = 0; i < 1000; ++i) {
        dir.write(std::format("f{}", i), "x");
    }
    const CancelToken token;
    MeasureOptions options;
    options.progress_interval = std::chrono::milliseconds{0};
    int told = 0;
    std::uint64_t last = 0;
    const Tally whole = nordend::fs::measure(dir.path, options, token, [&](const Tally& tally) {
        ++told;
        CHECK(tally.entries() > last);
        last = tally.entries();
    });
    CHECK(whole.files == 1000);
    CHECK(told == 3);  // at 256, 512 and 768 entries

    token.cancel();
    const Tally cancelled = nordend::fs::measure(dir.path, options, token);
    CHECK(cancelled.cancelled);
    CHECK_FALSE(cancelled.complete());
}

TEST_CASE("measure sums several trees, a hard link between them once") {
    const TempDir dir;
    fs::create_directories(dir.path / "a");
    fs::create_directories(dir.path / "b");
    dir.write("a/photo", std::string(100, 'p'));
    fs::create_hard_link(dir.path / "a" / "photo", dir.path / "b" / "photo");
    const CancelToken token;
    Measurer measurer{{}, token};
    measurer.add(dir.path / "a");
    measurer.add(dir.path / "b");
    CHECK(measurer.tally().files == 2);
    CHECK(measurer.tally().bytes == 100);
}

TEST_CASE("is_remote: network and FUSE file systems, fuseblk is local") {
    CHECK(nordend::fs::is_remote_type(0x6969, "nfs4"));
    CHECK(nordend::fs::is_remote_type(0xFF534D42, "cifs"));
    CHECK(nordend::fs::is_remote_type(0xFE534D42, "smb3"));
    CHECK(nordend::fs::is_remote_type(0x65735546, "fuse.sshfs"));
    CHECK(nordend::fs::is_remote_type(0x65735546, "fuse.gvfsd-fuse"));
    CHECK_FALSE(nordend::fs::is_remote_type(0x65735546, "fuseblk"));  // NTFS, exFAT disks
    CHECK_FALSE(nordend::fs::is_remote_type(0xEF53, "ext4"));
    CHECK_FALSE(nordend::fs::is_remote_type(0x9123683E, "btrfs"));
    CHECK_FALSE(nordend::fs::is_remote_type(0x01021994, "tmpfs"));
    const TempDir dir;
    CHECK_FALSE(nordend::fs::is_remote(dir.path));
}

TEST_CASE("fs types: network and removable FUSE classification") {
    CHECK(nordend::fs::is_network_fs_type("nfs4"));
    CHECK(nordend::fs::is_network_fs_type("smb3"));
    CHECK(nordend::fs::is_network_fs_type("fuse.rclone"));
    CHECK(nordend::fs::is_network_fs_type("fuse.sshfs"));
    CHECK(nordend::fs::is_network_fs_type("fuse.davfs2"));
    CHECK(nordend::fs::is_network_fs_type("fuse.kio-fuse"));
    CHECK(nordend::fs::is_network_fs_type("fuse.gvfsd-fuse"));
    CHECK(nordend::fs::is_remote_mount_type("fuse.gvfsd-fuse"));
    CHECK_FALSE(nordend::fs::is_network_fs_type("ext4"));
    CHECK_FALSE(nordend::fs::is_network_fs_type("fuseblk"));
    CHECK_FALSE(nordend::fs::is_network_fs_type("fuse.mtpfs"));

    CHECK(nordend::fs::is_removable_fs_type("fuse.mtpfs"));
    CHECK(nordend::fs::is_removable_fs_type("fuse.gphotofs"));
    CHECK(nordend::fs::is_removable_fs_type("fuse.ifuse"));
    CHECK_FALSE(nordend::fs::is_removable_fs_type("fuse.sshfs"));
    CHECK_FALSE(nordend::fs::is_removable_fs_type("vfat"));
}

TEST_CASE("storage_kind: mountinfo parsing and sysfs rotational flag") {
    using nordend::fs::block_storage_kind;
    using nordend::fs::mount_device;
    using nordend::fs::StorageKind;

    const std::string mountinfo =
        "22 1 0:21 / / rw,relatime shared:1 - btrfs /dev/nvme0n1p2 rw\n"
        "38 27 8:17 / /mnt/hdd rw,noatime - ext4 /dev/sdb1 rw\n";
    const auto root_dev = mount_device(mountinfo, 22);
    REQUIRE(root_dev.has_value());
    CHECK(major(root_dev->device) == 0);
    CHECK(minor(root_dev->device) == 21);
    CHECK(root_dev->source == "/dev/nvme0n1p2");

    const auto hdd_dev = mount_device(mountinfo, 38);
    REQUIRE(hdd_dev.has_value());
    CHECK(major(hdd_dev->device) == 8);
    CHECK(minor(hdd_dev->device) == 17);
    CHECK(hdd_dev->source == "/dev/sdb1");
    CHECK_FALSE(mount_device(mountinfo, 999).has_value());

    const TempDir sysfs;
    fs::create_directories(sysfs.path / "devices/nvme0/nvme0n1/queue");
    fs::create_directories(sysfs.path / "devices/nvme0/nvme0n1/nvme0n1p1");
    fs::create_directories(sysfs.path / "devices/sda/queue");
    fs::create_directories(sysfs.path / "dev/block");
    std::ofstream{sysfs.path / "devices/nvme0/nvme0n1/queue/rotational"} << "0\n";
    std::ofstream{sysfs.path / "devices/nvme0/nvme0n1/nvme0n1p1/partition"} << "1\n";
    std::ofstream{sysfs.path / "devices/sda/queue/rotational"} << "1\n";
    fs::create_directory_symlink(sysfs.path / "devices/nvme0/nvme0n1/nvme0n1p1",
                                 sysfs.path / "dev/block/259:1");
    fs::create_directory_symlink(sysfs.path / "devices/sda", sysfs.path / "dev/block/8:0");

    CHECK(block_storage_kind(makedev(259, 1), sysfs.path) == StorageKind::solid_state);
    CHECK(block_storage_kind(makedev(8, 0), sysfs.path) == StorageKind::spinning);
    CHECK(block_storage_kind(makedev(99, 99), sysfs.path) == StorageKind::unknown);
}

TEST_CASE("measure: parallel walk counts a large nested tree accurately") {
    const TempDir dir;
    // > 4096 items across subdirectories to exercise helper threads.
    constexpr int kFolders = 48;
    constexpr int kFilesPerFolder = 100;
    for (int d = 0; d < kFolders; ++d) {
        const fs::path sub = dir.path / std::format("dir_{:02d}", d);
        fs::create_directory(sub);
        for (int f = 0; f < kFilesPerFolder; ++f) {
            std::ofstream{sub / std::format("file_{:03d}", f)} << "1234";
        }
    }
    // Cross-folder hard link counted once.
    fs::create_hard_link(dir.path / "dir_00/file_000", dir.path / "dir_47/hardlink");

    const Tally tally = nordend::fs::measure(dir.path, {}, CancelToken{});
    CHECK(tally.folders == static_cast<std::uint64_t>(kFolders + 1));
    CHECK(tally.files == static_cast<std::uint64_t>((kFolders * kFilesPerFolder) + 1));
    CHECK(tally.bytes == static_cast<std::uint64_t>(kFolders * kFilesPerFolder * 4));
    CHECK(tally.complete());
}

TEST_CASE("mount_type_at: resolves deepest and last mount type without touching disk") {
    using nordend::fs::mount_type_at;

    const std::string table =
        "22 1 0:21 / / rw - ext4 /dev/nvme0n1p2 rw\n"
        "30 22 0:30 / /mnt/nas rw - autofs systemd-1 rw\n"
        "31 30 0:31 / /mnt/nas rw - nfs4 server:/share rw\n"
        "32 22 0:32 / /mnt/auto rw - autofs systemd-1 rw\n"
        "33 22 0:33 / /mnt/my\\040share rw - fuse.sshfs user@host:/ rw\n"
        "34 22 8:17 / /mnt/usb rw - fuseblk /dev/sdb1 rw\n"
        "35 22 0:35 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n";

    CHECK(mount_type_at(table, "/") == "ext4");
    CHECK(mount_type_at(table, "/home/me") == "ext4");
    CHECK(mount_type_at(table, "/mnt/nas") == "nfs4");
    CHECK(mount_type_at(table, "/mnt/nas/") == "nfs4");
    CHECK(mount_type_at(table, "/mnt/nas/photos/a.jpg") == "nfs4");
    CHECK(mount_type_at(table, "/mnt/nas2") == "ext4");
    CHECK(mount_type_at(table, "/mnt/auto") == "autofs");
    CHECK(mount_type_at(table, "/mnt/my share/doc") == "fuse.sshfs");
    CHECK(mount_type_at(table, "/mnt/usb") == "fuseblk");
    CHECK(mount_type_at(table, "/run/user/1000/gvfs/smb-share:server=nas,share=photos/a.jpg") ==
          "fuse.gvfsd-fuse");
    CHECK(mount_type_at(table, "relative/path").empty());
    CHECK(mount_type_at("", "/mnt/nas").empty());
}

TEST_CASE(
    "gvfs_invents_execute: classifies open descriptors from mountinfo without touching disk") {
    using nordend::fs::gvfs_invents_execute;

    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    fs::create_directories(gvfs);
    struct stat gvfs_stat{};
    REQUIRE(::stat(gvfs.c_str(), &gvfs_stat) == 0);
    const std::string table =
        std::format("1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n", major(gvfs_stat.st_dev),
                    minor(gvfs_stat.st_dev), fs::canonical(gvfs).string());

    const auto check_path = [&](const fs::path& folder, bool expected) {
        CAPTURE(folder);
        fs::create_directories(folder);
        const fs::path file = folder / "a.txt";
        std::ofstream{file} << "x";
        const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        CHECK(gvfs_invents_execute(fd, table) == expected);
        ::close(fd);
    };

    for (const char* name :
         {"dav:host=cloud,ssl=true", "davs:host=cloud", "dav+sd:host=Cloud._webdav._tcp.local",
          "davs+sd:host=Cloud._webdavs._tcp.local", "smb-share:server=nas,share=photos",
          "ftp:host=box", "ftps:host=box", "ftpis:host=box"}) {
        check_path(gvfs / name / "sub", true);
    }
    for (const char* name :
         {"sftp:host=box", "mtp:host=Pixel", "gphoto2:host=usb%3A001%2C004", "afc:host=iphone",
          "dav", "dav:", ":host=cloud", "DAV:host=cloud", "smb:server=nas"}) {
        check_path(gvfs / name, false);
    }
    check_path(dir.path / "dav:host=cloud", false);
    CHECK_FALSE(gvfs_invents_execute(-1, table));
}
