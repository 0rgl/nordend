#include "nordend/fs/erase.hpp"

#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/fs/trash.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::fs::ErasePlan;
using nordend::fs::TransferCallbacks;
using nordend::fs::TransferKind;
using nordend::fs::TransferProgress;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

Names listing(const fs::path& directory) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

void make(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file} << text;
}

TransferRequest erase(const fs::path& source, Names names) {
    return {.kind = TransferKind::erase,
            .source = source,
            .names = std::move(names),
            .destination = {},
            .force_copy = false};
}

void trash(const fs::path& source, const Names& names, const fs::path& home,
           const fs::path& top = {}) {
    const TransferResult result = nordend::fs::run_trash({.kind = TransferKind::trash,
                                                          .source = source,
                                                          .names = names,
                                                          .destination = home,
                                                          .force_copy = false,
                                                          .trash_top = top},
                                                         CancelToken{}, {});
    REQUIRE(result.errors.empty());
    REQUIRE(result.refused.empty());
}

}  // namespace

TEST_CASE("erase: files and folders go for good, sidecars along, links not followed") {
    const TempDir dir;
    const fs::path photos = dir.path / "photos";
    const fs::path elsewhere = dir.path / "elsewhere";
    make(photos / "P1.ORF", "raw");      // 3 bytes
    make(photos / "P1.ORF.xmp", "xmp");  // 3
    make(photos / "P2.ORF", "stays");
    make(photos / "Trip" / "a.txt", "aaaa");           // 4
    make(photos / "Trip" / "locked" / "b.txt", "bb");  // 2, in a folder that cannot be written
    fs::create_hard_link(photos / "Trip" / "a.txt", photos / "Trip" / "same.txt");
    make(elsewhere / "kept.txt", "kept");
    fs::create_directory_symlink(elsewhere, photos / "Trip" / "link");
    fs::permissions(photos / "Trip" / "locked", fs::perms::owner_read | fs::perms::owner_exec);

    const TransferRequest request = erase(photos, {"P1.ORF", "Trip", "missing"});
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    CHECK(plan.names == Names{"P1.ORF", "Trip"});
    CHECK(plan.items ==
          std::vector<fs::path>{photos / "P1.ORF", photos / "P1.ORF.xmp", photos / "Trip"});
    CHECK(plan.sidecars == 1);
    // P1.ORF, its sidecar, Trip, a.txt, same.txt, locked, b.txt, link.
    CHECK(plan.entries == 8);
    CHECK(plan.bytes == 3 + 3 + 4 + 2);  // the hard link once
    CHECK(plan.errors.size() == 1);

    const TransferResult result = nordend::fs::run_erase(request, CancelToken{}, {});
    CHECK(result.errors.size() == 1);  // "missing"
    CHECK(result.placed == Names{"P1.ORF", "Trip"});
    CHECK(result.files_done == 8);
    CHECK(listing(photos) == Names{"P2.ORF"});
    CHECK(listing(elsewhere) == Names{"kept.txt"});  // the link went, not what it points to
}

TEST_CASE("erase: a sidecar picked with its photo counts once; cancelled, nothing goes") {
    const TempDir dir;
    make(dir.path / "P1.ORF", "raw");
    make(dir.path / "P1.ORF.xmp", "xmp");
    const TransferRequest request = erase(dir.path, {"P1.ORF.xmp", "P1.ORF"});
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    CHECK(plan.names == Names{"P1.ORF"});
    CHECK(plan.items.size() == 2);
    CHECK(plan.sidecars == 0);  // asked for: nothing goes along unasked

    CancelToken stopped;
    stopped.cancel();
    const TransferResult result = nordend::fs::run_erase(request, stopped, {});
    CHECK(result.cancelled);
    CHECK(result.placed.empty());
    CHECK(listing(dir.path) == Names{"P1.ORF", "P1.ORF.xmp"});
}

TEST_CASE("erase: items of several folders go together") {
    const TempDir dir;
    for (const char* const name : {"a/x.jpg", "a/x.jpg.xmp", "b/x.jpg", "b/x.jpg.xmp", "b/y"}) {
        make(dir.path / name, "1");
    }
    const TransferRequest request =
        erase(dir.path, {"a/x.jpg", "b/x.jpg", "b/x.jpg.xmp", "missing/z"});
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    CHECK(plan.names == Names{"a/x.jpg", "b/x.jpg"});
    CHECK(plan.sidecars == 1);
    CHECK(plan.entries == 4);
    CHECK(plan.errors.size() == 1);
    // One inside another goes with it, and is counted once.
    CHECK(nordend::fs::plan_erase(erase(dir.path, {"b/y", "b"}), CancelToken{}).entries == 4);
    static_cast<void>(nordend::fs::run_erase(request, CancelToken{}, {}));
    CHECK(listing(dir.path / "a").empty());
    CHECK(listing(dir.path / "b") == Names{"y"});
}

TEST_CASE("erase: a folder swapped for a link after the look at it leads nowhere") {
    // What the callback waits for: the planning's end, the first file gone.
    for (const std::size_t after : {0U, 1U}) {
        CAPTURE(after);
        const TempDir dir;
        const fs::path in = dir.path / "in";
        const fs::path out = dir.path / "out";
        for (const char* const name : {"in/a/x.jpg", "in/b/x.jpg", "in/b/x.jpg.xmp", "in/b/Day/y",
                                       "out/x.jpg", "out/x.jpg.xmp", "out/Day/y"}) {
            make(dir.path / name, name);
        }
        const TransferCallbacks swap{
            .progress =
                [&](const TransferProgress& progress) {
                    if (progress.files_done == after && !fs::is_symlink(in / "b")) {
                        fs::rename(in / "b", in / "away");
                        fs::create_directory_symlink(out, in / "b");
                    }
                },
            .resolve = {}};
        const TransferResult result =
            nordend::fs::run_erase(erase(in, {"a/x.jpg", "b/x.jpg", "b/Day"}), CancelToken{}, swap);
        REQUIRE(fs::is_symlink(in / "b"));
        CHECK(listing(out) == Names{"Day", "x.jpg", "x.jpg.xmp"});
        CHECK(fs::exists(out / "Day" / "y"));
        CHECK(listing(in / "away") == Names{"Day", "x.jpg", "x.jpg.xmp"});
        CHECK(result.placed == Names{"a/x.jpg"});
        CHECK(result.errors == Names{"b/x.jpg: Not a directory", "b/Day: Not a directory"});
    }
}

TEST_CASE("erase: a name never reaches the folder itself or outside it") {
    const TempDir dir;
    make(dir.path / "in" / "Trip" / "a", "1");
    make(dir.path / "out", "1");
    const Names names{"Trip/..", ".", "..", "../out", "Trip/../../out", (dir.path / "out").string(),
                      ""};
    const TransferRequest request = erase(dir.path / "in", names);
    CHECK(nordend::fs::plan_erase(request, CancelToken{}).items.empty());
    CHECK(nordend::fs::run_erase(request, CancelToken{}, {}).errors.size() == names.size());
    CHECK(fs::exists(dir.path / "out"));
    CHECK(fs::exists(dir.path / "in" / "Trip" / "a"));
}

TEST_CASE("erase: items of another disk are left out") {
    const TempDir dir;
    make(dir.path / "x", "1");
    // Only planned: nothing is deleted.
    const ErasePlan plan = nordend::fs::plan_erase(
        erase("/", {(dir.path / "x").lexically_relative("/").string(), "proc/version"}),
        CancelToken{});
    CHECK(plan.items == std::vector<fs::path>{dir.path / "x"});
    CHECK(plan.errors.size() == 1);
}

TEST_CASE("erase: from the trash folder, the .trashinfo and directorysizes follow") {
    const TempDir dir;
    const fs::path home = dir.path / "Trash";
    const fs::path photos = dir.path / "photos";
    make(photos / "P1.ORF", "raw");
    make(photos / "P1.ORF.xmp", "xmp");
    make(photos / "Trip" / "a.txt", "a");
    make(photos / "Old" / "b.txt", "b");
    trash(photos, {"P1.ORF", "Trip", "Old"}, home);
    REQUIRE(listing(home / "files") == Names{"Old", "P1.ORF", "P1.ORF.xmp", "Trip"});

    const TransferRequest request{
        .kind = TransferKind::erase,
        .source = nordend::fs::trash_path(),
        .names = {(home / "files" / "P1.ORF").string(), (home / "files" / "Trip").string()},
        .destination = {},
        .force_copy = false};
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    CHECK(plan.names == Names{"P1.ORF", "Trip"});
    CHECK(plan.sidecars == 1);
    const TransferResult result = nordend::fs::run_erase(request, CancelToken{}, {});
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"P1.ORF", "Trip"});
    CHECK(listing(home / "files") == Names{"Old"});
    CHECK(listing(home / "info") == Names{"Old.trashinfo"});
    std::ifstream sizes{home / "directorysizes"};
    std::string line;
    REQUIRE(std::getline(sizes, line));
    CHECK(line.ends_with(" Old"));
    CHECK_FALSE(std::getline(sizes, line));
}

TEST_CASE("erase: emptying the trash empties every trash, orphans and directorysizes too") {
    const TempDir dir;
    const fs::path home = dir.path / "Trash";
    const fs::path photos = dir.path / "photos";
    const fs::path disk = dir.path / "disk";
    make(photos / "a.txt", "a");
    make(photos / "Trip" / "b.txt", "b");
    make(disk / "shots" / "P1.ORF", "raw");
    trash(photos, {"a.txt", "Trip"}, home);
    trash(disk / "shots", {"P1.ORF"}, home, disk);
    const fs::path disk_trash = disk / std::format(".Trash-{}", geteuid());
    make(home / "info" / "gone.txt.trashinfo", "[Trash Info]\nPath=/gone.txt\n");  // an orphan
    make(disk_trash / "files" / "no-info.txt", "x");  // an item without its info: it goes too
    REQUIRE(fs::exists(home / "directorysizes"));

    TransferRequest request{.kind = TransferKind::empty_trash,
                            .source = nordend::fs::trash_path(),
                            .names = {home.string(), disk_trash.string()},
                            .destination = {},
                            .force_copy = false};
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    CHECK(plan.items.size() == 4);
    CHECK(plan.entries == 5);  // a.txt, Trip, b.txt, P1.ORF, no-info.txt
    const TransferResult result = nordend::fs::run_erase(request, CancelToken{}, {});
    CHECK(result.errors.empty());
    CHECK(result.files_done == 5);
    for (const fs::path& trash : {home, disk_trash}) {
        CHECK(listing(trash / "files").empty());
        CHECK(listing(trash / "info").empty());
        CHECK_FALSE(fs::exists(trash / "directorysizes"));
    }
    CHECK(nordend::fs::list_trash(
              {.home = home, .tops = std::vector<fs::path>{disk}, .uid = geteuid()})
              .empty());
}

TEST_CASE("erase: the mount points at or under an item, by name") {
    const std::vector<fs::path> points{
        "/", "/home", "/home/u/Trip/usb", "/home/u/Trip", "/home/u/Tripod", "/home/u/Trip/a/b c"};
    CHECK(nordend::fs::mounts_within("/home/u/Trip", points) ==
          std::vector<fs::path>{"/home/u/Trip/usb", "/home/u/Trip", "/home/u/Trip/a/b c"});
    CHECK(nordend::fs::mounts_within("/home/u/Trip/a", points) ==
          std::vector<fs::path>{"/home/u/Trip/a/b c"});
    CHECK(nordend::fs::mounts_within("/home/u/Photos", points).empty());
}

TEST_CASE("erase: a mount point is told from a folder, links not followed") {
    // Looked at only: /proc is mounted wherever these tests run.
    CHECK(nordend::fs::is_mount_point_at(AT_FDCWD, "/proc"));
    const int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(root >= 0);
    CHECK(nordend::fs::is_mount_point_at(root, "proc"));
    close(root);
    CHECK_FALSE(nordend::fs::is_mount_point_at(AT_FDCWD, "/proc/self"));  // a link

    const TempDir dir;
    make(dir.path / "Trip" / "a.txt", "a");
    fs::create_directory_symlink("/proc", dir.path / "Trip" / "proc");
    CHECK_FALSE(nordend::fs::is_mount_point_at(AT_FDCWD, (dir.path / "Trip").string()));
    CHECK_FALSE(nordend::fs::is_mount_point_at(AT_FDCWD, (dir.path / "Trip" / "proc").string()));
    // A link to a mount point is only a link: it goes, and nothing is refused.
    const ErasePlan plan = nordend::fs::plan_erase(erase(dir.path, {"Trip"}), CancelToken{});
    CHECK(plan.mounted.empty());
    CHECK(plan.names == Names{"Trip"});
}

TEST_CASE("erase: an item a file system is mounted in is refused whole, nothing counted") {
    // Only planned, never run: /proc stands for a disk mounted in a folder.
    const ErasePlan plan = nordend::fs::plan_erase(erase("/", {"proc"}), CancelToken{});
    REQUIRE(plan.mounted.size() == 1);
    CHECK(plan.mounted.front().name == "proc");
    CHECK(plan.mounted.front().point == "/proc");
    CHECK(plan.mounted.front().at_item);
    CHECK(plan.names.empty());
    CHECK(plan.items.empty());
    CHECK(plan.entries == 0);
}

TEST_CASE("erase: a folder standing for a mounted disk refuses the delete; the trash keeps it") {
    const TempDir dir;
    make(dir.path / "photos" / "Trip" / "usb" / "on-the-disk.txt", "x");
    make(dir.path / "photos" / "a.txt", "a");
    const fs::path table = dir.path / "mountinfo";
    std::ofstream{table} << "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
                         << "2 1 8:17 / "
                         << fs::canonical(dir.path / "photos" / "Trip" / "usb").string()
                         << " rw - ext4 /dev/sdb1 rw\n";
    TransferRequest request = erase(dir.path / "photos", {"a.txt", "Trip"});
    request.mount_table = table;
    const ErasePlan plan = nordend::fs::plan_erase(request, CancelToken{});
    REQUIRE(plan.mounted.size() == 1);
    CHECK(plan.mounted.front().name == "Trip");
    CHECK_FALSE(plan.mounted.front().at_item);
    const TransferResult result = nordend::fs::run_erase(request, CancelToken{}, {});
    CHECK(result.placed.empty());  // all or nothing
    CHECK(result.errors == Names{"Trip: a disk is mounted in it"});
    CHECK(listing(dir.path / "photos") == Names{"Trip", "a.txt"});
    CHECK(fs::exists(dir.path / "photos" / "Trip" / "usb" / "on-the-disk.txt"));
}

TEST_CASE("erase: a deeply nested folder is removed on a worker thread") {
    const TempDir dir;
    fs::path leaf = dir.path;
    for (int i = 0; i < 200; ++i) {
        leaf /= "d";
    }
    make(leaf / "f", "deep");

    TransferResult result;
    std::thread worker{
        [&] { result = nordend::fs::run_erase(erase(dir.path, {"d"}), CancelToken{}, {}); }};
    worker.join();

    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"d"});
    CHECK(result.files_done == 201);
    CHECK(listing(dir.path).empty());
}
