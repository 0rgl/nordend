// Making archives (ROADMAP 0.9.0, step 5): run_compress read back by Nordend's own engine (in this
// process, tests/main.cpp), by unzip and GNU tar when they are installed, and extracted again.
#include "nordend/fs/compress.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/archive/archive.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::archive::Entry;
using nordend::archive::Format;
using nordend::archive::Type;
using nordend::fs::run_compress;
using nordend::fs::TransferKind;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

std::string read_file(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::ifstream in{path, std::ios::binary};
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

void write_file(const fs::path& path, const std::string& bytes) {
    std::ofstream out{path, std::ios::binary};
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// tree/{a.txt, città.txt, run.sh (0755), big.bin (300 kB), empty/, deep/<long name>.txt, link ->
// a.txt}
fs::path make_tree(const fs::path& root) {
    const fs::path tree = root / "tree";
    fs::create_directories(tree / "empty");
    fs::create_directories(tree / "deep");
    write_file(tree / "a.txt", "hello\n");
    write_file(tree / "città.txt", "accents\n");
    write_file(tree / "run.sh", "#!/bin/sh\n");
    fs::permissions(tree / "run.sh", fs::perms::owner_all | fs::perms::group_read |
                                         fs::perms::group_exec | fs::perms::others_read |
                                         fs::perms::others_exec);
    std::string big;
    for (int i = 0; i < 30000; ++i) {
        big += std::to_string(i * 7919) + "\n";  // compresses, but not to nothing
    }
    write_file(tree / "big.bin", big);
    write_file(tree / "deep" / (std::string(120, 'n') + ".txt"), "a long name\n");
    fs::create_symlink("a.txt", tree / "link");
    const timespec when{.tv_sec = 1794744000, .tv_nsec = 0};
    const std::array<timespec, 2> times{when, when};
    ::utimensat(AT_FDCWD, (tree / "a.txt").c_str(), times.data(), 0);
    return tree;
}

TransferResult compress(const fs::path& source, std::vector<std::string> names,
                        const fs::path& destination, std::string name, bool tar_gz,
                        const nordend::core::CancelToken& token = {}) {
    return run_compress({.kind = TransferKind::compress,
                         .source = source,
                         .names = std::move(names),
                         .destination = destination,
                         .force_copy = false,
                         .archive_name = std::move(name),
                         .tar_gz = tar_gz},
                        token, {});
}

const Entry* find(const nordend::archive::Listing& listing, std::string_view path) {
    const auto it = std::ranges::find(listing.entries, path, &Entry::path);
    return it == listing.entries.end() ? nullptr : &*it;
}

// The bytes of an entry, read back by the engine.
std::string bytes_of(const fs::path& archive, Format format, const Entry& entry) {
    const int out = ::memfd_create("compress-test", MFD_CLOEXEC);
    REQUIRE(out >= 0);
    const nordend::archive::Read read =
        nordend::archive::read_archive_entry(archive, format, entry, out, UINT64_MAX);
    CHECK(read.failure == nordend::archive::Failure::none);
    std::string bytes(read.bytes, '\0');
    CHECK(::pread(out, bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size()));
    ::close(out);
    return bytes;
}

bool have(const char* program) {
    const std::string command = std::string{"command -v "} + program + " > /dev/null 2>&1";
    return std::system(command.c_str()) == 0;  // NOLINT(cert-env33-c): a test, fixed words
}

int run(const std::string& command) {
    return std::system(command.c_str());  // NOLINT(cert-env33-c): a test, paths quoted
}

std::string quoted(const fs::path& path) { return "'" + path.string() + "'"; }

bool no_temporary(const fs::path& folder) {
    return std::ranges::none_of(fs::directory_iterator{folder}, [](const fs::directory_entry& e) {
        return e.path().filename().string().starts_with(".nordend-part-");
    });
}

bool run_until(nordend::core::EventLoop& loop, const std::function<bool()>& done) {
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

}  // namespace

TEST_CASE("compress: a folder swapped for a link after the look at it leads nowhere") {
    const TempDir dir;
    const fs::path in = dir.path / "in";
    const fs::path out = dir.path / "out";
    for (const char* const name : {"in/b/Day/y", "in/b/x", "out/Day/y", "out/x"}) {
        fs::create_directories((dir.path / name).parent_path());
        write_file(dir.path / name, name);
    }
    int calls = 0;
    // Before the walk, and before the first file is read.
    for (const int at : {1, 6}) {
        CAPTURE(at);
        calls = 0;
        const nordend::fs::TransferCallbacks swap{
            .progress = {}, .resolve = {}, .wait_if_paused = [&] {
                if (++calls == at) {
                    fs::rename(in / "b", in / "away");
                    fs::create_directory_symlink(out, in / "b");
                }
            }};
        const TransferResult result = run_compress({.kind = TransferKind::compress,
                                                    .source = in,
                                                    .names = {"b/Day", "b/x"},
                                                    .destination = dir.path,
                                                    .archive_name = "x.zip"},
                                                   {}, swap);
        REQUIRE(fs::is_symlink(in / "b"));
        CHECK_FALSE(result.refused.empty());
        CHECK_FALSE(fs::exists(dir.path / "x.zip"));
        CHECK(no_temporary(dir.path));
        fs::remove(in / "b");
        fs::rename(in / "away", in / "b");
    }
}

TEST_CASE("compress: names proposed for an archive") {
    using nordend::fs::archive_name_for;
    CHECK(archive_name_for({"Trip"}, true, false) == "Trip.zip");
    CHECK(archive_name_for({"photo.jpg"}, false, true) == "photo.tar.gz");
    CHECK(archive_name_for({"v1.2 notes"}, true, false) == "v1.2 notes.zip");
    CHECK(archive_name_for({".bashrc"}, false, false) == ".bashrc.zip");
    CHECK(archive_name_for({"backup.tar.xz"}, false, false) == "backup.zip");
    CHECK(archive_name_for({"a", "b"}, false, true) == "Archive.tar.gz");
}

TEST_CASE("compress: a zip and a tar.gz read back as they were made") {
    TempDir dir;
    const fs::path tree = make_tree(dir.path);
    for (const bool tar_gz : {false, true}) {
        CAPTURE(tar_gz);
        const std::string name = tar_gz ? "tree.tar.gz" : "tree.zip";
        const TransferResult made = compress(dir.path, {"tree"}, dir.path, name, tar_gz);
        REQUIRE(made.refused.empty());
        CHECK(made.errors.empty());
        CHECK(made.placed == std::vector<std::string>{name});
        CHECK(made.files_done == 5);
        CHECK(no_temporary(dir.path));
        const fs::path archive = dir.path / name;
        nordend::fs::forget_archive_trees();
        const nordend::archive::Listing listing = nordend::archive::list_archive(archive);
        REQUIRE(listing.failure == nordend::archive::Failure::none);
        CHECK(listing.format == (tar_gz ? Format::tar_gzip : Format::zip));
        const Entry* a = find(listing, "tree/a.txt");
        REQUIRE(a != nullptr);
        CHECK(a->mtime == 1794744000);
        CHECK(bytes_of(archive, listing.format, *a) == "hello\n");
        const Entry* big = find(listing, "tree/big.bin");
        REQUIRE(big != nullptr);
        CHECK(bytes_of(archive, listing.format, *big) == read_file(tree / "big.bin"));
        if (!tar_gz) {
            CHECK(big->packed < big->size);  // each zip entry deflated (a tar.gz: the whole)
        }
        const Entry* accents = find(listing, "tree/città.txt");
        REQUIRE(accents != nullptr);
        const Entry* run_sh = find(listing, "tree/run.sh");
        REQUIRE(run_sh != nullptr);
        CHECK(run_sh->mode == 0755);
        const Entry* empty = find(listing, "tree/empty/");
        REQUIRE(empty != nullptr);
        CHECK(empty->type == Type::directory);
        const Entry* link = find(listing, "tree/link");
        REQUIRE(link != nullptr);
        CHECK(link->type == Type::symlink);
        CHECK(link->link == "a.txt");
        CHECK(find(listing, "tree/deep/" + std::string(120, 'n') + ".txt") != nullptr);

        // Extracted again by Nordend: the same files.
        const fs::path out = dir.path / (tar_gz ? "out-tar" : "out-zip");
        fs::create_directories(out);
        const TransferResult back = nordend::fs::run_extract({.kind = TransferKind::copy,
                                                              .source = archive,
                                                              .names = {"tree"},
                                                              .destination = out,
                                                              .force_copy = false},
                                                             {}, {});
        CHECK(back.errors.empty());
        CHECK(read_file(out / "tree" / "big.bin") == read_file(tree / "big.bin"));
        CHECK(read_file(out / "tree" / "città.txt") == "accents\n");
        CHECK(fs::is_empty(out / "tree" / "empty"));
        CHECK(fs::read_symlink(out / "tree" / "link") == "a.txt");

        // And by the tools everyone has.
        if (!tar_gz && have("unzip")) {
            CHECK(run("unzip -tq " + quoted(archive) + " > /dev/null") == 0);
        }
        if (tar_gz && have("tar")) {
            const fs::path by_tar = dir.path / "by-tar";
            fs::create_directories(by_tar);
            CHECK(run("tar xzf " + quoted(archive) + " -C " + quoted(by_tar)) == 0);
            CHECK(read_file(by_tar / "tree" / "big.bin") == read_file(tree / "big.bin"));
            CHECK(read_file(by_tar / "tree" / "deep" / (std::string(120, 'n') + ".txt")) ==
                  "a long name\n");
            CHECK(fs::read_symlink(by_tar / "tree" / "link") == "a.txt");
        }
    }
}

TEST_CASE("compress: a name taken gets a number before its ending; nothing replaced") {
    TempDir dir;
    make_tree(dir.path);
    write_file(dir.path / "tree.zip", "mine");
    write_file(dir.path / "tree.tar.gz", "mine too");
    CHECK(compress(dir.path, {"tree"}, dir.path, "tree.zip", false).placed ==
          std::vector<std::string>{"tree 2.zip"});
    CHECK(compress(dir.path, {"tree"}, dir.path, "tree.tar.gz", true).placed ==
          std::vector<std::string>{"tree 2.tar.gz"});
    CHECK(read_file(dir.path / "tree.zip") == "mine");
    CHECK(read_file(dir.path / "tree.tar.gz") == "mine too");
}

TEST_CASE("compress: what is not a file is said and left out; stopped, nothing is left") {
    TempDir dir;
    make_tree(dir.path);
    REQUIRE(::mkfifo((dir.path / "tree" / "pipe").c_str(), 0644) == 0);
    const TransferResult made = compress(dir.path, {"tree"}, dir.path, "t.zip", false);
    CHECK(made.errors == std::vector<std::string>{"tree/pipe: not a file, left out"});
    CHECK(made.placed == std::vector<std::string>{"t.zip"});

    nordend::core::CancelToken token;
    token.cancel();
    const TransferResult stopped = compress(dir.path, {"tree"}, dir.path, "s.zip", false, token);
    CHECK(stopped.cancelled);
    CHECK_FALSE(fs::exists(dir.path / "s.zip"));
    CHECK(no_temporary(dir.path));
    CHECK(compress(dir.path, {"tree"}, dir.path, "a/b.zip", false).refused ==
          "No name for the archive");
}

TEST_CASE("compress: more than 65535 entries make a ZIP64 directory, read back whole") {
    TempDir dir;
    const fs::path many = dir.path / "many";
    fs::create_directories(many);
    constexpr int files = 66000;
    for (int i = 0; i < files; ++i) {
        std::ofstream{many / std::to_string(i)};
    }
    const TransferResult made = compress(dir.path, {"many"}, dir.path, "many.zip", false);
    REQUIRE(made.refused.empty());
    nordend::fs::forget_archive_trees();
    const nordend::archive::Listing listing = nordend::archive::list_archive(dir.path / "many.zip");
    CHECK(listing.failure == nordend::archive::Failure::none);
    CHECK(listing.entries.size() == files + 1);  // the folder too
    if (have("unzip")) {
        CHECK(run("unzip -tq " + quoted(dir.path / "many.zip") + " > /dev/null") == 0);
    }
}

TEST_CASE("compress: from the Browser, renamed at once") {
    TempDir dir;
    make_tree(dir.path);
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::views::Browser browser{loop,    pool,
                                    watcher, nordend::fs::MimeDatabase::load(),
                                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    browser.set_home_trash(dir.path / "Trash");
    browser.go_to(dir.path, "tree");
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.compress(true);
    REQUIRE(run_until(loop, [&] {
        return fs::exists(dir.path / "tree.tar.gz") && !browser.status_bar().transfer();
    }));
    CHECK(browser.status_bar().message() == "Compressed 5 files into “tree.tar.gz”");
    CHECK(browser.name_editor().active());
}

TEST_CASE("compress: destination folder stays open during compress and closes after") {
    const auto open_descriptors = [] {
        return std::ranges::distance(fs::directory_iterator{"/proc/self/fd"});
    };
    const auto holds_inode = [](dev_t device, ino_t inode) {
        std::error_code ignored;
        for (const fs::directory_entry& entry : fs::directory_iterator{"/proc/self/fd", ignored}) {
            int fd = -1;
            try {
                fd = std::stoi(entry.path().filename().string());
            } catch (...) {
                continue;
            }
            struct stat info{};
            if (fd >= 0 && ::fstat(fd, &info) == 0 && info.st_dev == device &&
                info.st_ino == inode) {
                return true;
            }
        }
        return false;
    };

    TempDir dir;
    make_tree(dir.path);
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    struct stat out_info{};
    REQUIRE(::stat(out.c_str(), &out_info) == 0);

    bool pinned_while_preparing = false;
    const auto before = open_descriptors();
    const TransferResult made = nordend::fs::run_compress(
        {.kind = nordend::fs::TransferKind::compress,
         .source = dir.path,
         .names = {"tree"},
         .destination = out,
         .archive_name = "tree.zip",
         .tar_gz = false},
        {},
        {.progress =
             [&](const nordend::fs::TransferProgress& progress) {
                 if (progress.preparing && holds_inode(out_info.st_dev, out_info.st_ino)) {
                     pinned_while_preparing = true;
                 }
             },
         .resolve = nullptr});
    CHECK(made.refused.empty());
    CHECK(made.errors.empty());
    CHECK(pinned_while_preparing);
    CHECK(open_descriptors() == before);
}

TEST_CASE("compress: onto a gvfs mount checks the finished archive") {
    TempDir dir;
    make_tree(dir.path);
    const fs::path out = dir.path / "out";
    fs::create_directories(out);
    struct stat out_info{};
    REQUIRE(::stat(out.c_str(), &out_info) == 0);
    const TempDir elsewhere;
    const fs::path table = elsewhere.path / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n",
                                        major(out_info.st_dev), minor(out_info.st_dev),
                                        fs::canonical(out).string());

    // Normal compress onto gvfs succeeds and passes the post-rename size check.
    const TransferResult ok = run_compress({.kind = TransferKind::compress,
                                            .source = dir.path,
                                            .names = {"tree"},
                                            .destination = out,
                                            .mount_table = table,
                                            .archive_name = "tree.zip",
                                            .tar_gz = false},
                                           {}, {});
    CHECK(ok.refused.empty());
    CHECK(ok.errors.empty());
    CHECK(ok.placed == std::vector<std::string>{"tree.zip"});
    CHECK(fs::exists(out / "tree.zip"));

    // Temporary archive vanishes at close/rename (server refused it): refused, nothing placed.
    bool removed = false;
    const TransferResult refused = run_compress(
        {.kind = TransferKind::compress,
         .source = dir.path,
         .names = {"tree"},
         .destination = out,
         .mount_table = table,
         .archive_name = "gone.zip",
         .tar_gz = false},
        {},
        {.progress =
             [&](const nordend::fs::TransferProgress& progress) {
                 if (removed || progress.preparing) {
                     return;
                 }
                 std::error_code ignored;
                 for (const fs::directory_entry& entry : fs::directory_iterator{out, ignored}) {
                     if (entry.path().filename().string().starts_with(".nordend-part-")) {
                         fs::remove(entry.path(), ignored);
                         removed = true;
                     }
                 }
             },
         .resolve = nullptr});
    CHECK(removed);
    CHECK_FALSE(refused.refused.empty());
    CHECK(refused.placed.empty());
    CHECK_FALSE(fs::exists(out / "gone.zip"));
}

TEST_CASE("compress: files from gvfs WebDAV, Samba and FTP shares lose execute bits in archives") {
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    const fs::path smb = gvfs / "smb-share:server=nas,share=docs";
    const fs::path sftp = gvfs / "sftp:host=box";
    const fs::path local_lookalike = dir.path / "dav:host=cloud";
    const fs::path out = dir.path / "out";
    fs::create_directories(smb / "Folder");
    fs::create_directories(sftp / "Folder");
    fs::create_directories(local_lookalike / "Folder");
    fs::create_directories(out);

    for (const fs::path& base : {smb, sftp, local_lookalike}) {
        write_file(base / "Folder" / "run.sh", "#!/bin/sh\n");
        REQUIRE(::chmod((base / "Folder" / "run.sh").c_str(), 0755) == 0);
        write_file(base / "Folder" / "note.txt", "hello\n");
        REQUIRE(::chmod((base / "Folder" / "note.txt").c_str(), 0700) == 0);
        REQUIRE(::chmod((base / "Folder").c_str(), 0755) == 0);
    }

    struct stat gvfs_info{};
    REQUIRE(::stat(gvfs.c_str(), &gvfs_info) == 0);
    const fs::path table = dir.path / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n",
                                        major(gvfs_info.st_dev), minor(gvfs_info.st_dev),
                                        fs::canonical(gvfs).string());

    for (const bool tar_gz : {false, true}) {
        CAPTURE(tar_gz);
        const std::string ext = tar_gz ? ".tar.gz" : ".zip";

        const TransferResult from_smb = run_compress({.kind = TransferKind::compress,
                                                      .source = smb,
                                                      .names = {"Folder"},
                                                      .destination = out,
                                                      .mount_table = table,
                                                      .archive_name = "smb" + ext,
                                                      .tar_gz = tar_gz},
                                                     {}, {});
        REQUIRE(from_smb.refused.empty());
        CHECK(from_smb.errors.empty());
        nordend::fs::forget_archive_trees();
        const nordend::archive::Listing smb_list =
            nordend::archive::list_archive(out / ("smb" + ext));
        REQUIRE(smb_list.failure == nordend::archive::Failure::none);
        const Entry* const smb_run = find(smb_list, "Folder/run.sh");
        const Entry* const smb_note = find(smb_list, "Folder/note.txt");
        const Entry* const smb_dir = find(smb_list, "Folder/");
        REQUIRE(smb_run != nullptr);
        REQUIRE(smb_note != nullptr);
        REQUIRE(smb_dir != nullptr);
        CHECK((smb_run->mode & 0777U) == 0644U);
        CHECK((smb_note->mode & 0777U) == 0600U);
        CHECK((smb_dir->mode & 0777U) == 0755U);

        // sftp and a local folder named like a share keep execute bits.
        for (const auto& [src, prefix] : {std::pair{sftp, std::string{"sftp"}},
                                          std::pair{local_lookalike, std::string{"loc"}}}) {
            const TransferResult kept = run_compress({.kind = TransferKind::compress,
                                                      .source = src,
                                                      .names = {"Folder"},
                                                      .destination = out,
                                                      .mount_table = table,
                                                      .archive_name = prefix + ext,
                                                      .tar_gz = tar_gz},
                                                     {}, {});
            REQUIRE(kept.refused.empty());
            CHECK(kept.errors.empty());
            nordend::fs::forget_archive_trees();
            const nordend::archive::Listing list =
                nordend::archive::list_archive(out / (prefix + ext));
            REQUIRE(list.failure == nordend::archive::Failure::none);
            const Entry* const kept_run = find(list, "Folder/run.sh");
            REQUIRE(kept_run != nullptr);
            CHECK((kept_run->mode & 0777U) == 0755U);
        }
    }
}
