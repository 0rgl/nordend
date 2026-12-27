#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/batch_rename.hpp"
#include "nordend/fs/compress.hpp"
#include "nordend/fs/directory.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/erase.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/links.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "nordend/fs/permissions.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/folder.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryWatcher;
using nordend::fs::MimeDatabase;
using nordend::fs::TransferKind;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
using nordend::views::Browser;
using nordend::views::Folder;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

const fs::path kArchives = fs::path{NORDEND_TEST_DATA} / "archive";

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

struct stat stat_of(const fs::path& path) {
    struct stat info{};
    REQUIRE(::stat(path.c_str(), &info) == 0);
    return info;
}

fs::path write_mountinfo(const fs::path& dir, const fs::path& mount_point, std::string_view type) {
    const struct stat info = stat_of(mount_point);
    const fs::path table = dir / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - {} source rw\n", major(info.st_dev),
                                        minor(info.st_dev), fs::canonical(mount_point).string(),
                                        type);
    return table;
}

const std::shared_ptr<const MimeDatabase>& mime() {
    static const std::shared_ptr<const MimeDatabase> kDatabase = MimeDatabase::load();
    return kDatabase;
}

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

// A test fixture with a simulated gvfs mount holding a phone (mtp:host=Pixel) alongside an sftp
// share (sftp:host=nas), plus a regular disk directory named "mtp:host=x" and a symlink to the
// phone.
struct PhoneTree {
    TempDir dir;
    fs::path gvfs = dir.path / "gvfs";
    fs::path phone = gvfs / "mtp:host=Pixel";
    fs::path dcim = phone / "DCIM";
    fs::path sftp = gvfs / "sftp:host=nas";
    fs::path local_mtp = dir.path / "mtp:host=x";
    fs::path local = dir.path / "local";
    fs::path phone_link = dir.path / "phone-link";
    fs::path table;

    PhoneTree() {
        fs::create_directories(dcim);
        fs::create_directories(sftp);
        fs::create_directories(local_mtp);
        fs::create_directories(local);
        std::ofstream{dcim / "IMG_0001.JPG"} << "photo";
        std::ofstream{sftp / "note.txt"} << "share";
        std::ofstream{local / "from_disk.txt"} << "disk";
        std::ofstream{local_mtp / "ok.txt"} << "local";
        fs::create_directory_symlink(dcim, phone_link);
        table = write_mountinfo(dir.path, gvfs, "fuse.gvfsd-fuse");
    }
};

}  // namespace

TEST_CASE("phone: is_phone_path classifies standalone, gvfs, kio-fuse, local, and symlinks") {
    using nordend::fs::is_phone_path;

    const std::string table =
        "22 1 0:21 / / rw - ext4 /dev/nvme0n1p2 rw\n"
        "30 22 0:30 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "31 22 0:31 / /run/user/1000/kio-fuse-abc rw - fuse.kio-fuse kio-fuse rw\n"
        "32 22 0:32 / /mnt/mtpfs rw - fuse.mtpfs mtpfs rw\n"
        "33 22 0:33 / /mnt/jmtpfs rw - fuse.jmtpfs jmtpfs rw\n"
        "34 22 0:34 / /mnt/simple rw - fuse.simple-mtpfs simple-mtpfs rw\n"
        "35 22 0:35 / /mnt/aft rw - fuse.aft-mtp-mount aft-mtp-mount rw\n"
        "36 22 0:36 / /mnt/camera rw - fuse.gphotofs gphotofs rw\n"
        "37 22 0:37 / /mnt/iphone rw - fuse.ifuse ifuse rw\n"
        "38 22 0:38 / /mnt/my\\040phone rw - fuse.jmtpfs jmtpfs rw\n";

    // Standalone phone and camera FUSE mounts.
    for (const char* path : {"/mnt/mtpfs", "/mnt/mtpfs/DCIM/a.jpg", "/mnt/jmtpfs",
                             "/mnt/jmtpfs/Internal/a.jpg", "/mnt/simple", "/mnt/simple/DCIM",
                             "/mnt/aft", "/mnt/aft/DCIM", "/mnt/camera", "/mnt/camera/DCIM/a.jpg",
                             "/mnt/iphone", "/mnt/iphone/DCIM/a.jpg", "/mnt/my phone/DCIM"}) {
        CAPTURE(path);
        CHECK(is_phone_path(table, path));
    }

    // gvfs: mtp:, gphoto2:, afc: are read-only phones/cameras; network shares stay writable.
    CHECK(is_phone_path(table, "/run/user/1000/gvfs/mtp:host=Google_Pixel_8"));
    CHECK(is_phone_path(table, "/run/user/1000/gvfs/mtp:host=Google_Pixel_8/Internal/DCIM"));
    CHECK(is_phone_path(table, "/run/user/1000/gvfs/gphoto2:host=usb%3A001%2C004/DCIM"));
    CHECK(is_phone_path(table, "/run/user/1000/gvfs/afc:host=00008110/DCIM"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/sftp:host=nas/home"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/smb-share:server=nas,share=photos"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/ftp:host=example.com/pub"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/dav:host=cloud.example,ssl=true"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/sftp:host=nas/mtp:host=fake"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/gvfs/mtp"));

    // kio-fuse: camera and mtp first components are phones/cameras; others stay writable.
    CHECK(is_phone_path(table, "/run/user/1000/kio-fuse-abc/camera"));
    CHECK(is_phone_path(table, "/run/user/1000/kio-fuse-abc/camera/Canon/DCIM"));
    CHECK(is_phone_path(table, "/run/user/1000/kio-fuse-abc/mtp"));
    CHECK(is_phone_path(table, "/run/user/1000/kio-fuse-abc/mtp/Pixel/DCIM"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/kio-fuse-abc"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/kio-fuse-abc/sftp/host/camera"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/kio-fuse-abc/smb/host/mtp"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/kio-fuse-abc/camera2/DCIM"));
    CHECK_FALSE(is_phone_path(table, "/run/user/1000/kio-fuse-abc/mtp2/DCIM"));

    // Regular disk folders with matching names are not phones.
    CHECK_FALSE(is_phone_path(table, "/home/me/mtp:host=x"));
    CHECK_FALSE(is_phone_path(table, "/home/me/mtp:host=x/DCIM"));
    CHECK_FALSE(is_phone_path(table, "/home/me/gphoto2:host=x"));
    CHECK_FALSE(is_phone_path(table, "/home/me/afc:host=x"));
    CHECK_FALSE(is_phone_path(table, "/home/me/camera/DCIM"));
    CHECK_FALSE(is_phone_path(table, "/home/me/mtp/DCIM"));
    CHECK_FALSE(is_phone_path(table, "relative/mtp:host=x"));
    CHECK_FALSE(is_phone_path("", "/mnt/mtpfs"));

    // Symlink on a regular disk leading onto a phone is caught by the folder's real path.
    const PhoneTree t;
    const std::string mountinfo = read_file(t.table);
    CHECK(is_phone_path(mountinfo, t.dcim));
    CHECK(is_phone_path(mountinfo, t.phone_link));
    CHECK(is_phone_path(mountinfo, t.phone_link / "sub"));
    CHECK_FALSE(is_phone_path(mountinfo, t.sftp));
    CHECK_FALSE(is_phone_path(mountinfo, t.local_mtp));

    // Relative symlink chain and symlink loop do not hang.
    fs::create_directory_symlink("phone-link", t.dir.path / "chain");
    CHECK(is_phone_path(mountinfo, t.dir.path / "chain"));
    fs::create_symlink("loop_b", t.dir.path / "loop_a");
    fs::create_symlink("loop_a", t.dir.path / "loop_b");
    CHECK_FALSE(is_phone_path(mountinfo, t.dir.path / "loop_a"));
}

TEST_CASE("phone: copy and move onto phone, and move off phone, are refused; copy off works") {
    const PhoneTree t;
    const std::string expected = nordend::fs::phone_read_only_text();

    // Copy onto mtp:host=... refused; nothing written.
    TransferResult res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                    .source = t.local,
                                                    .names = {"from_disk.txt"},
                                                    .destination = t.dcim,
                                                    .mount_table = t.table},
                                                   {}, {});
    CHECK(res.refused == expected);
    CHECK_FALSE(fs::exists(t.dcim / "from_disk.txt"));

    // Copy through a symlink leading onto the phone is refused too.
    res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                     .source = t.local,
                                     .names = {"from_disk.txt"},
                                     .destination = t.phone_link,
                                     .mount_table = t.table},
                                    {}, {});
    CHECK(res.refused == expected);
    CHECK_FALSE(fs::exists(t.dcim / "from_disk.txt"));

    // Move onto phone (even with make_destination for a missing folder) refused before mkdir.
    const fs::path missing_sub = t.dcim / "created_by_undo";
    res = nordend::fs::run_transfer({.kind = TransferKind::move,
                                     .source = t.local,
                                     .names = {"from_disk.txt"},
                                     .destination = missing_sub,
                                     .mount_table = t.table,
                                     .make_destination = true},
                                    {}, {});
    CHECK(res.refused == expected);
    CHECK_FALSE(fs::exists(missing_sub));
    CHECK(fs::exists(t.local / "from_disk.txt"));

    // Move off phone onto disk is refused; file stays on phone.
    res = nordend::fs::run_transfer({.kind = TransferKind::move,
                                     .source = t.dcim,
                                     .names = {"IMG_0001.JPG"},
                                     .destination = t.local,
                                     .mount_table = t.table},
                                    {}, {});
    CHECK(res.refused == expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));
    CHECK_FALSE(fs::exists(t.local / "IMG_0001.JPG"));

    // Copy off phone onto disk works.
    res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                     .source = t.dcim,
                                     .names = {"IMG_0001.JPG"},
                                     .destination = t.local,
                                     .mount_table = t.table},
                                    {}, {});
    CHECK(res.refused.empty());
    CHECK(res.errors.empty());
    CHECK(read_file(t.local / "IMG_0001.JPG") == "photo");
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // sftp:host=... alongside on the same gvfs mount stays writable.
    res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                     .source = t.local,
                                     .names = {"from_disk.txt"},
                                     .destination = t.sftp,
                                     .mount_table = t.table},
                                    {}, {});
    CHECK(res.refused.empty());
    CHECK(res.errors.empty());
    CHECK(read_file(t.sftp / "from_disk.txt") == "disk");

    // A regular folder named "mtp:host=x" stays writable.
    res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                     .source = t.local,
                                     .names = {"from_disk.txt"},
                                     .destination = t.local_mtp,
                                     .mount_table = t.table},
                                    {}, {});
    CHECK(res.refused.empty());
    CHECK(res.errors.empty());
    CHECK(read_file(t.local_mtp / "from_disk.txt") == "disk");

    // Standalone phone mount (fuse.jmtpfs, fuse.aft-mtp-mount) also refuses copy onto it.
    for (const std::string_view type : {"fuse.jmtpfs", "fuse.aft-mtp-mount"}) {
        CAPTURE(type);
        const TempDir standalone;
        const fs::path device = standalone.path / "phone";
        fs::create_directories(device);
        const fs::path mt = write_mountinfo(standalone.path, device, type);
        res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                         .source = t.local,
                                         .names = {"from_disk.txt"},
                                         .destination = device,
                                         .mount_table = mt},
                                        {}, {});
        CHECK(res.refused == expected);
        CHECK_FALSE(fs::exists(device / "from_disk.txt"));
    }
}

TEST_CASE("phone: new folder, new file, drop save, renames, links, permissions, archive ops") {
    const PhoneTree t;
    const std::string expected = nordend::fs::phone_read_only_text();

    // New folder.
    const nordend::fs::MadeFolder made_dir =
        nordend::fs::make_folder(t.dcim, "New Folder", t.table);
    CHECK(made_dir.error);
    CHECK(made_dir.problem == expected);
    CHECK_FALSE(fs::exists(t.dcim / "New Folder"));
    const nordend::fs::MadeFolder link_dir =
        nordend::fs::make_folder(t.phone_link, "ViaLink", t.table);
    CHECK(link_dir.error);
    CHECK(link_dir.problem == expected);
    CHECK_FALSE(fs::exists(t.dcim / "ViaLink"));
    CHECK_FALSE(nordend::fs::make_folder(t.sftp, "Allowed", t.table).error);
    CHECK(fs::is_directory(t.sftp / "Allowed"));

    // New file (empty and from template).
    const nordend::fs::MadeFile made_empty =
        nordend::fs::make_file(t.dcim, "New File", {}, t.table);
    CHECK(made_empty.error);
    CHECK(made_empty.problem == expected);
    CHECK_FALSE(fs::exists(t.dcim / "New File"));
    const nordend::fs::MadeFile made_tpl =
        nordend::fs::make_file(t.dcim, "Copy.txt", t.local / "from_disk.txt", t.table);
    CHECK(made_tpl.error);
    CHECK(made_tpl.problem == expected);
    CHECK_FALSE(fs::exists(t.dcim / "Copy.txt"));
    CHECK_FALSE(nordend::fs::make_file(t.sftp, "Allowed.txt", {}, t.table).error);

    // Dropped text and stream.
    const nordend::fs::Saved saved_txt =
        nordend::fs::save_text(t.dcim, "hello", "Dropped text", t.table);
    CHECK(saved_txt.problem == nordend::fs::SaveProblem::refused);
    CHECK(saved_txt.why == expected);
    CHECK_FALSE(fs::exists(t.dcim / "Dropped text.txt"));

    std::array<int, 2> pipe_fds{-1, -1};
    REQUIRE(::pipe2(pipe_fds.data(), O_CLOEXEC | O_NONBLOCK) == 0);
    REQUIRE(::write(pipe_fds[1], "hello", 5) == 5);
    ::close(pipe_fds[1]);
    const nordend::fs::Saved saved_stream = nordend::fs::save_stream(
        t.dcim, pipe_fds[0], "Dropped text", nordend::fs::Saving::text, CancelToken{}, {}, t.table);
    ::close(pipe_fds[0]);
    CHECK(saved_stream.problem == nordend::fs::SaveProblem::refused);
    CHECK(saved_stream.why == expected);
    CHECK_FALSE(fs::exists(t.dcim / "Dropped text.txt"));

    // Single rename, batch rename, multi-folder rename_paths.
    const nordend::fs::Renamed renamed =
        nordend::fs::rename_entry(t.dcim, "IMG_0001.JPG", "RENAMED.JPG", t.table);
    CHECK(renamed.error);
    CHECK(renamed.problem == expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));
    CHECK_FALSE(fs::exists(t.dcim / "RENAMED.JPG"));

    const std::array<nordend::fs::NameChange, 1> batch_changes{
        {{.from = "IMG_0001.JPG", .to = "BATCH.JPG"}}};
    const nordend::fs::BatchRenamed batch =
        nordend::fs::rename_batch(t.dcim, batch_changes, t.table);
    CHECK(batch.problem == expected);
    CHECK(batch.renamed.empty());
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    const std::array<nordend::fs::PlacedItem, 1> path_changes{
        {{.from = t.dcim / "IMG_0001.JPG", .to = t.dcim / "PATHS.JPG"}}};
    const nordend::fs::PathsRenamed paths_renamed =
        nordend::fs::rename_paths(t.phone, path_changes, t.table);
    CHECK(paths_renamed.problem == expected);
    CHECK(paths_renamed.renamed.empty());
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Renaming the symlink itself on the regular disk is allowed (does not touch the phone).
    const nordend::fs::Renamed link_renamed =
        nordend::fs::rename_entry(t.dir.path, "phone-link", "phone-link-2", t.table);
    CHECK_FALSE(link_renamed.error);
    CHECK(fs::is_symlink(t.dir.path / "phone-link-2"));
    CHECK_FALSE(nordend::fs::rename_entry(t.dir.path, "phone-link-2", "phone-link", t.table).error);

    // Symbolic link creation on phone refused.
    const TransferResult linked = nordend::fs::run_link({.kind = TransferKind::link,
                                                         .source = t.dcim,
                                                         .names = {"IMG_0001.JPG"},
                                                         .destination = t.dcim,
                                                         .mount_table = t.table},
                                                        {}, {});
    CHECK(linked.refused == expected);
    CHECK(linked.placed.empty());

    // Archive extraction onto phone refused.
    nordend::fs::forget_archive_trees();
    const TransferResult extracted = nordend::fs::run_extract({.kind = TransferKind::copy,
                                                               .source = kArchives / "basic.zip",
                                                               .names = {"a.txt"},
                                                               .destination = t.dcim,
                                                               .mount_table = t.table},
                                                              {}, {});
    CHECK(extracted.refused == expected);
    CHECK_FALSE(fs::exists(t.dcim / "a.txt"));

    // Archive compression onto phone refused; compressing FROM phone onto local disk works.
    const TransferResult compressed_on = nordend::fs::run_compress({.kind = TransferKind::compress,
                                                                    .source = t.dcim,
                                                                    .names = {"IMG_0001.JPG"},
                                                                    .destination = t.dcim,
                                                                    .mount_table = t.table,
                                                                    .archive_name = "photos.zip"},
                                                                   {}, {});
    CHECK(compressed_on.refused == expected);
    CHECK_FALSE(fs::exists(t.dcim / "photos.zip"));

    const TransferResult compressed_off = nordend::fs::run_compress({.kind = TransferKind::compress,
                                                                     .source = t.dcim,
                                                                     .names = {"IMG_0001.JPG"},
                                                                     .destination = t.local,
                                                                     .mount_table = t.table,
                                                                     .archive_name = "photos.zip"},
                                                                    {}, {});
    CHECK(compressed_off.refused.empty());
    CHECK(compressed_off.errors.empty());
    CHECK(fs::exists(t.local / "photos.zip"));

    // Permissions (set_running and restore_modes) on phone and via symlink refused.
    REQUIRE(::chmod((t.dcim / "IMG_0001.JPG").c_str(), 0644) == 0);
    const nordend::fs::ModeResult mode_res =
        nordend::fs::set_running({t.dcim / "IMG_0001.JPG"}, true, t.table);
    CHECK(mode_res.changed.empty());
    CHECK(mode_res.errors == std::vector<std::string>{expected});
    CHECK((stat_of(t.dcim / "IMG_0001.JPG").st_mode & 0777) == 0644);

    const nordend::fs::ModeResult link_mode =
        nordend::fs::set_running({t.phone_link / "IMG_0001.JPG"}, true, t.table);
    CHECK(link_mode.changed.empty());
    CHECK(link_mode.errors == std::vector<std::string>{expected});

    const nordend::fs::ModeResult restored_mode = nordend::fs::restore_modes(
        {{.path = t.dcim / "IMG_0001.JPG", .before = 0755, .after = 0644}}, true, t.table);
    CHECK(restored_mode.changed.empty());
    CHECK(restored_mode.errors == std::vector<std::string>{expected});
    CHECK((stat_of(t.dcim / "IMG_0001.JPG").st_mode & 0777) == 0644);
}

TEST_CASE("phone: permanent delete, trash, and restore onto phone are refused; file stays") {
    const PhoneTree t;
    const std::string expected = nordend::fs::phone_read_only_text();

    // Permanent delete (plan_erase and run_erase) refused and file stays.
    const TransferRequest erase_req{.kind = TransferKind::erase,
                                    .source = t.dcim,
                                    .names = {"IMG_0001.JPG"},
                                    .destination = {},
                                    .mount_table = t.table};
    const nordend::fs::ErasePlan plan = nordend::fs::plan_erase(erase_req, CancelToken{});
    CHECK(plan.refused == expected);
    CHECK(plan.items.empty());

    const TransferResult erased = nordend::fs::run_erase(erase_req, CancelToken{}, {});
    CHECK(erased.refused == expected);
    CHECK(erased.erased.empty());
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Deleting via a symlinked folder leading onto the phone is refused too.
    const TransferRequest link_erase{.kind = TransferKind::erase,
                                     .source = t.phone_link,
                                     .names = {"IMG_0001.JPG"},
                                     .destination = {},
                                     .mount_table = t.table};
    CHECK(nordend::fs::plan_erase(link_erase, CancelToken{}).refused == expected);
    CHECK(nordend::fs::run_erase(link_erase, CancelToken{}, {}).refused == expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Deleting the symlink itself from the local folder removes only the symlink, not the phone.
    const fs::path disposable = t.dir.path / "link-to-remove";
    fs::create_directory_symlink(t.dcim, disposable);
    const TransferResult link_removed = nordend::fs::run_erase({.kind = TransferKind::erase,
                                                                .source = t.dir.path,
                                                                .names = {"link-to-remove"},
                                                                .destination = {},
                                                                .mount_table = t.table},
                                                               CancelToken{}, {});
    CHECK(link_removed.refused.empty());
    CHECK(link_removed.errors.empty());
    CHECK_FALSE(fs::is_symlink(disposable));
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Deleting, trashing, moving, or renaming the phone directory itself from the gvfs root is
    // refused too (unlike a symlink on a regular disk).
    const TransferRequest root_erase{.kind = TransferKind::erase,
                                     .source = t.gvfs,
                                     .names = {"mtp:host=Pixel"},
                                     .destination = {},
                                     .mount_table = t.table};
    CHECK(nordend::fs::plan_erase(root_erase, CancelToken{}).refused == expected);
    CHECK(nordend::fs::run_erase(root_erase, CancelToken{}, {}).refused == expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    CHECK(nordend::fs::run_trash({.kind = TransferKind::trash,
                                  .source = t.gvfs,
                                  .names = {"mtp:host=Pixel"},
                                  .destination = t.dir.path / "Trash",
                                  .mount_table = t.table},
                                 CancelToken{}, {})
              .refused == expected);
    CHECK(nordend::fs::run_transfer({.kind = TransferKind::move,
                                     .source = t.gvfs,
                                     .names = {"mtp:host=Pixel"},
                                     .destination = t.local,
                                     .mount_table = t.table},
                                    {}, {})
              .refused == expected);
    CHECK(nordend::fs::rename_entry(t.gvfs, "mtp:host=Pixel", "renamed", t.table).problem ==
          expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Move to Trash from phone refused and file stays.
    const TransferResult trashed = nordend::fs::run_trash({.kind = TransferKind::trash,
                                                           .source = t.dcim,
                                                           .names = {"IMG_0001.JPG"},
                                                           .destination = t.dir.path / "Trash",
                                                           .mount_table = t.table},
                                                          CancelToken{}, {});
    CHECK(trashed.refused == expected);
    CHECK(fs::exists(t.dcim / "IMG_0001.JPG"));

    // Restore targeting a phone path refused without creating folders or moving the item.
    const fs::path trash = t.dir.path / "Trash";
    fs::create_directories(trash / "files");
    fs::create_directories(trash / "info");
    std::ofstream{trash / "files" / "restored.jpg"} << "data";
    std::ofstream{trash / "info" / "restored.jpg.trashinfo"}
        << nordend::fs::trash_info(t.dcim / "restored_sub" / "restored.jpg", 1'700'000'000);
    const TransferResult restored =
        nordend::fs::run_restore({.kind = TransferKind::restore,
                                  .source = nordend::fs::trash_path(),
                                  .names = {(trash / "files" / "restored.jpg").string()},
                                  .destination = {},
                                  .mount_table = t.table},
                                 CancelToken{}, {});
    CHECK_FALSE(restored.errors.empty());
    CHECK(restored.placed.empty());
    CHECK_FALSE(fs::exists(t.dcim / "restored_sub"));
    CHECK(fs::exists(trash / "files" / "restored.jpg"));
}

TEST_CASE("phone: read_directory marks phone non-writable, sftp writable; Browser menu & save") {
    const PhoneTree t;
    const std::string expected = nordend::fs::phone_read_only_text();

    // read_directory reports writable=false on phone, writable=true on sftp beside it.
    nordend::fs::ReadOptions opts;
    opts.fstab.clear();
    opts.mount_table = t.table;
    const nordend::fs::ReadResult phone_read =
        nordend::fs::read_directory(t.dcim, CancelToken{}, opts, [](auto&&) {});
    CHECK_FALSE(phone_read.error);
    CHECK_FALSE(phone_read.writable);
    const nordend::fs::ReadResult sftp_read =
        nordend::fs::read_directory(t.sftp, CancelToken{}, opts, [](auto&&) {});
    CHECK_FALSE(sftp_read.error);
    CHECK(sftp_read.writable);

    // Browser hides write-only menu items on phone, keeps them on sftp.
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime(), [] {}, [](nordend::ui::CursorShape) {}};
    browser.set_mountinfo(t.table);
    browser.open(t.dcim);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> folder = browser.columns().focused_folder();
        return folder && !folder->model().loading();
    }));
    const std::shared_ptr<Folder> phone_folder = browser.columns().focused_folder();
    REQUIRE(phone_folder != nullptr);
    CHECK_FALSE(phone_folder->is_writable());

    phone_folder->select_name("IMG_0001.JPG");
    nordend::ui::KeyEvent menu_key;
    menu_key.keysym = XKB_KEY_Menu;
    browser.key(menu_key, Browser::Clock::now());
    REQUIRE(browser.context_menu().is_open());
    const auto has_id = [&](std::string_view id) {
        return std::ranges::any_of(browser.context_menu().items(),
                                   [id](const auto& item) { return item.id == id; });
    };
    CHECK_FALSE(has_id("compress_zip"));
    CHECK_FALSE(has_id("compress_tar"));
    CHECK_FALSE(has_id("create_link"));
    browser.context_menu().close();

    // sftp alongside on the same gvfs mount is writable in Browser.
    browser.open(t.sftp);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> folder = browser.columns().focused_folder();
        return folder && folder->path() == t.sftp && !folder->model().loading();
    }));
    CHECK(browser.columns().focused_folder()->is_writable());

    // File chooser save mode refuses saving onto a phone (and through a symlink to it).
    std::vector<std::vector<fs::path>> chosen;
    Browser::Pick save_opt;
    save_opt.save = true;
    save_opt.name = "out.txt";
    browser.set_pick(
        save_opt, [&](Browser::Picked picked) { chosen.push_back(std::move(picked.paths)); },
        [] {});
    browser.open(t.phone_link);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> folder = browser.columns().focused_folder();
        return folder && folder->path() == t.phone_link && !folder->model().loading();
    }));
    nordend::ui::KeyEvent enter;
    enter.keysym = XKB_KEY_Return;
    browser.key(enter, Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return browser.status_bar().message() == expected; }));
    CHECK(chosen.empty());

    // File chooser save-files mode refuses saving onto a phone too.
    Browser::Pick files_opt;
    files_opt.files = {"a.txt", "b.txt"};
    browser.set_pick(
        files_opt, [&](Browser::Picked picked) { chosen.push_back(std::move(picked.paths)); },
        [] {});
    browser.open(t.dcim);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> folder = browser.columns().focused_folder();
        return folder && folder->path() == t.dcim && !folder->model().loading();
    }));
    browser.accept_pick();
    REQUIRE(run_until(loop, [&] { return browser.status_bar().message() == expected; }));
    CHECK(chosen.empty());

    // Saving onto a local symlink that targets a file on a phone is refused too.
    fs::create_symlink(t.dcim / "IMG_0001.JPG", t.local / "phone_file_link.jpg");
    Browser::Pick link_save_opt;
    link_save_opt.save = true;
    link_save_opt.name = "phone_file_link.jpg";
    browser.set_pick(
        link_save_opt, [&](Browser::Picked picked) { chosen.push_back(std::move(picked.paths)); },
        [] {});
    browser.open(t.local);
    REQUIRE(run_until(loop, [&] {
        const std::shared_ptr<Folder> folder = browser.columns().focused_folder();
        return folder && folder->path() == t.local && !folder->model().loading();
    }));
    browser.key(enter, Browser::Clock::now());
    REQUIRE(run_until(loop, [&] { return browser.status_bar().message() == expected; }));
    CHECK(chosen.empty());
}

TEST_CASE("a folder merged into a phone mounted below the destination is refused") {
    const TempDir dir;
    const fs::path device = dir.path / "home" / "phone";
    const fs::path from = dir.path / "from";
    fs::create_directories(device);
    fs::create_directories(from / "phone");
    std::ofstream{from / "phone" / "new.txt"} << "disk";
    const fs::path table = write_mountinfo(dir.path, device, "fuse.jmtpfs");
    const TransferResult res = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = from,
         .names = {"phone"},
         .destination = dir.path / "home",
         .mount_table = table},
        {},
        {.progress = {}, .resolve = [](const auto&) { return nordend::fs::Resolution::replace; }});
    CAPTURE(res.refused);
    CHECK_FALSE(fs::exists(device / "new.txt"));
    CHECK_FALSE(res.errors.empty());
}

TEST_CASE("phone: deeper subfolders merged into a nested phone mount are refused") {
    const TempDir dir;
    const fs::path device = dir.path / "home" / "outer" / "inner" / "phone";
    const fs::path from = dir.path / "from";
    fs::create_directories(device);
    fs::create_directories(from / "outer" / "inner" / "phone");
    std::ofstream{from / "outer" / "inner" / "phone" / "deep.txt"} << "disk";
    const fs::path table = write_mountinfo(dir.path, device, "fuse.jmtpfs");

    const TransferResult copy_res = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = from,
         .names = {"outer"},
         .destination = dir.path / "home",
         .mount_table = table},
        {},
        {.progress = {}, .resolve = [](const auto&) { return nordend::fs::Resolution::replace; }});
    CHECK_FALSE(fs::exists(device / "deep.txt"));
    CHECK_FALSE(copy_res.errors.empty());

    const TransferResult move_res = nordend::fs::run_transfer(
        {.kind = TransferKind::move,
         .source = from,
         .names = {"outer"},
         .destination = dir.path / "home",
         .mount_table = table},
        {},
        {.progress = {}, .resolve = [](const auto&) { return nordend::fs::Resolution::replace; }});
    CHECK_FALSE(fs::exists(device / "deep.txt"));
    CHECK(fs::exists(from / "outer" / "inner" / "phone" / "deep.txt"));
    CHECK_FALSE(move_res.refused.empty());
}
