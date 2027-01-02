#include "nordend/fs/transfer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <linux/magic.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/origin.hpp"
#include "nordend/fs/transfer_queue.hpp"
#include "nordend/views/undo.hpp"
#include "rename_probe.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::Conflict;
using nordend::fs::PlacedItem;
using nordend::fs::Resolution;
using nordend::fs::TransferCallbacks;
using nordend::fs::TransferId;
using nordend::fs::TransferKind;
using nordend::fs::TransferProgress;
using nordend::fs::TransferQueue;
using nordend::fs::TransferRequest;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(10s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

Names listing(const fs::path& directory) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

struct stat stat_of(const fs::path& path) {
    struct stat info{};
    REQUIRE(lstat(path.c_str(), &info) == 0);
    return info;
}

// A mount table (/proc/self/mountinfo's format) in which folder's disk is of that type.
fs::path table_of(const fs::path& in, const fs::path& folder, std::string_view type) {
    const struct stat info = stat_of(folder);
    const fs::path table = in / "mountinfo";
    std::ofstream{table} << std::format("1 0 {}:{} / {} rw - {} source rw\n", major(info.st_dev),
                                        minor(info.st_dev), fs::canonical(folder).string(), type);
    return table;
}

// Answers every conflict the same way, counting them.
struct Answer {
    Resolution resolution{Resolution::skip};
    int asked{0};

    TransferCallbacks callbacks() {
        return {.progress = nullptr, .resolve = [this](const Conflict& /*conflict*/) {
                    ++asked;
                    return resolution;
                }};
    }
};

// from/{P1.ORF, P1.ORF.xmp, P1_01.ORF.xmp, notes.txt, link -> notes.txt, Trip/{a.jpg, deep/b.jpg}}
// and an empty to/.
struct Tree {
    TempDir dir;
    fs::path from = dir.path / "from";
    fs::path to = dir.path / "to";

    Tree() {
        fs::create_directories(from / "Trip" / "deep");
        fs::create_directories(to);
        for (const char* name : {"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "notes.txt", "Trip/a.jpg",
                                 "Trip/deep/b.jpg"}) {
            std::ofstream{from / name} << name;
        }
        fs::create_symlink("notes.txt", from / "link");
        // An old date and odd permissions, to see them kept.
        const std::array<timespec, 2> times{timespec{.tv_sec = 1'000'000'000, .tv_nsec = 5},
                                            timespec{.tv_sec = 1'100'000'000, .tv_nsec = 7}};
        REQUIRE(utimensat(AT_FDCWD, (from / "P1.ORF").c_str(), times.data(), 0) == 0);
        fs::permissions(from / "notes.txt",
                        fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
    }

    TransferResult run(TransferKind kind, Names names, const TransferCallbacks& callbacks = {},
                       bool force_copy = false, const CancelToken& token = {},
                       fs::path mount_table = "/proc/self/mountinfo") {
        return nordend::fs::run_transfer({.kind = kind,
                                          .source = from,
                                          .names = std::move(names),
                                          .destination = to,
                                          .force_copy = force_copy,
                                          .mount_table = std::move(mount_table)},
                                         token, callbacks);
    }
};

// A folder on /dev/shm, removed with everything in it.
struct Removed {
    fs::path path;

    explicit Removed(fs::path made) : path{std::move(made)} {}

    Removed(const Removed&) = delete;
    Removed& operator=(const Removed&) = delete;
    Removed(Removed&&) = delete;
    Removed& operator=(Removed&&) = delete;

    ~Removed() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

}  // namespace

TEST_CASE("transfer: a copy keeps contents, dates, permissions, links; sidecars come along") {
    Tree t;
    std::vector<TransferProgress> seen;
    const TransferResult result =
        t.run(TransferKind::copy, {"P1.ORF", "notes.txt", "link", "Trip"},
              {.progress = [&](const TransferProgress& progress) { seen.push_back(progress); },
               .resolve = nullptr});
    CHECK(result.refused.empty());
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"P1.ORF", "notes.txt", "link", "Trip"});
    CHECK(listing(t.to) ==
          Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "Trip", "link", "notes.txt"});
    CHECK(listing(t.to / "Trip") == Names{"a.jpg", "deep"});
    CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
    CHECK(read_file(t.to / "P1_01.ORF.xmp") == "P1_01.ORF.xmp");
    CHECK(fs::read_symlink(t.to / "link") == "notes.txt");
    CHECK(stat_of(t.to / "P1.ORF").st_mtim.tv_sec == 1'100'000'000);
    CHECK(stat_of(t.to / "P1.ORF").st_mtim.tv_nsec == 7);
    CHECK((stat_of(t.to / "notes.txt").st_mode & 0777) == 0640);
    CHECK(listing(t.from).size() == 6);  // the sources stay

    // Progress: adding up first, then every file, all of the bytes.
    REQUIRE_FALSE(seen.empty());
    CHECK(seen.front().preparing);
    CHECK(seen.back().files_done == 7);
    CHECK(seen.back().files_total == 7);
    CHECK(seen.back().bytes_done == seen.back().bytes_total);
    CHECK(seen.back().bytes_total > 0);
}

TEST_CASE("transfer: a move on one disk renames; between disks it copies, then deletes") {
    Tree t;
    const ino_t inode = stat_of(t.from / "P1.ORF").st_ino;
    TransferResult result = t.run(TransferKind::move, {"P1.ORF", "Trip"});
    CHECK(result.errors.empty());
    CHECK(stat_of(t.to / "P1.ORF").st_ino == inode);  // the same file: renamed
    CHECK(listing(t.to) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "Trip"});
    CHECK(listing(t.from) == Names{"link", "notes.txt"});

    // The path between disks, forced: a new file, the old one gone, the folder too.
    Tree u;
    const ino_t before = stat_of(u.from / "P1.ORF").st_ino;
    result = u.run(TransferKind::move, {"P1.ORF", "Trip", "link"}, {}, true);
    CHECK(result.errors.empty());
    CHECK(stat_of(u.to / "P1.ORF").st_ino != before);
    CHECK(stat_of(u.to / "P1.ORF").st_mtim.tv_sec == 1'100'000'000);
    CHECK(read_file(u.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
    CHECK(fs::is_symlink(u.to / "link"));
    CHECK(listing(u.from) == Names{"notes.txt"});

    // Into the folder it is in: nothing to do.
    result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                        .source = u.from,
                                        .names = {"notes.txt"},
                                        .destination = u.from},
                                       {}, {});
    CHECK(result.placed == Names{"notes.txt"});
}

TEST_CASE("transfer: a copy drops setuid and setgid, a move between disks keeps them") {
    const auto modes = [](const fs::path& top) {
        std::vector<unsigned> found;
        for (const char* name : {"P1.ORF", "notes.txt", "Trip", "Trip/deep"}) {
            found.push_back(stat_of(top / name).st_mode & 07777U);
        }
        return found;
    };
    // Whether the bits could be set: a build sandbox (Nix's) refuses them, a folder of another
    // group drops setgid quietly.
    const auto set_modes = [&modes](const fs::path& top) {
        return ::chmod((top / "P1.ORF").c_str(), 04755) == 0 &&
               ::chmod((top / "notes.txt").c_str(), 02750) == 0 &&
               ::chmod((top / "Trip").c_str(), 02755) == 0 &&
               ::chmod((top / "Trip" / "deep").c_str(), 01777) == 0 &&
               modes(top) == std::vector<unsigned>{04755, 02750, 02755, 01777};
    };
    Tree t;
    if (!set_modes(t.from)) {
        MESSAGE("setuid and setgid cannot be set here: skipped");
        return;
    }
    TransferResult result = t.run(TransferKind::copy, {"P1.ORF", "notes.txt", "Trip"});
    CHECK(result.errors.empty());
    // As cp: the bits go, a folder's sticky bit stays.
    CHECK(modes(t.to) == std::vector<unsigned>{0755, 0750, 0755, 01777});

    // Into a folder whose new folders take its group (setgid): as cp, the copies keep that.
    Tree shared;
    REQUIRE(::chmod((shared.from / "Trip").c_str(), 0755) == 0);
    REQUIRE(::chmod((shared.from / "Trip" / "deep").c_str(), 0755) == 0);
    REQUIRE(::chmod(shared.to.c_str(), 02775) == 0);
    result = shared.run(TransferKind::copy, {"P1.ORF", "Trip"});
    CHECK(result.errors.empty());
    CHECK((stat_of(shared.to / "Trip").st_mode & 07777U) == 02755);
    CHECK((stat_of(shared.to / "Trip" / "deep").st_mode & 07777U) == 02755);
    CHECK((stat_of(shared.to / "P1.ORF").st_mode & 07000U) == 0);  // files take only the group

    Tree u;
    REQUIRE(set_modes(u.from));
    result = u.run(TransferKind::move, {"P1.ORF", "notes.txt", "Trip"}, {}, true);
    CHECK(result.errors.empty());
    CHECK(modes(u.to) == std::vector<unsigned>{04755, 02750, 02755, 01777});
}

TEST_CASE("transfer: a program that asks before it runs still asks as a copy, and moved") {
    Tree t;
    const fs::path tool = t.from / "P1.ORF";
    ::chmod(tool.c_str(), 0755);
    if (::setxattr(tool.c_str(), nordend::fs::kOriginAttribute, "https://example.org/t", 21, 0) !=
        0) {
        MESSAGE("no user attributes here: skipped");
        return;
    }
    TransferResult result = t.run(TransferKind::copy, {"P1.ORF", "notes.txt"});
    CHECK(result.errors.empty());
    CHECK(nordend::fs::origin_of(t.to / "P1.ORF") == "https://example.org/t");
    CHECK((stat_of(t.to / "P1.ORF").st_mode & 0777U) == 0755);
    CHECK_FALSE(nordend::fs::origin_of(t.to / "notes.txt").has_value());

    // Between disks (a copy, then a delete): the same.
    Tree u;
    ::chmod((u.from / "P1.ORF").c_str(), 0755);
    REQUIRE(::setxattr((u.from / "P1.ORF").c_str(), nordend::fs::kOriginAttribute,
                       "nordend:extracted", 17, 0) == 0);
    result = u.run(TransferKind::move, {"P1.ORF"}, {}, true);
    CHECK(result.errors.empty());
    CHECK(nordend::fs::origin_of(u.to / "P1.ORF") == "nordend:extracted");
}

TEST_CASE("transfer: between two file systems the bytes go through read and write") {
    // /dev/shm is a tmpfs of its own: copy_file_range refuses (EXDEV), the fallback copies.
    std::string pattern = "/dev/shm/nordend-test-XXXXXX";
    if (mkdtemp(pattern.data()) == nullptr) {
        MESSAGE("no /dev/shm: skipped");
        return;
    }

    const Removed other_disk{fs::path{pattern}};
    Tree t;
    if (stat_of(other_disk.path).st_dev == stat_of(t.from).st_dev) {
        MESSAGE("/dev/shm on the same file system as the temporary folder: skipped");
        return;
    }
    // Several buffers and a piece: every byte different from its neighbours.
    std::string data(std::size_t{1} << 20U, '\0');
    data += "-a tail";
    for (std::size_t i = 0; i < data.size() - 7; ++i) {
        data[i] = static_cast<char>((i * 31U) % 251U);
    }
    std::ofstream{t.from / "big.raw", std::ios::binary} << data;

    std::vector<TransferProgress> seen;
    const TransferResult result = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = t.from,
         .names = {"big.raw"},
         .destination = other_disk.path,
         .force_copy = false},
        {},
        {.progress = [&](const TransferProgress& p) { seen.push_back(p); }, .resolve = nullptr});
    CHECK(result.errors.empty());
    CHECK(read_file(other_disk.path / "big.raw") == data);
    CHECK(listing(other_disk.path) == Names{"big.raw"});  // no temporary left
    REQUIRE_FALSE(seen.empty());
    CHECK(seen.back().bytes_done == data.size());
}

TEST_CASE("transfer: a large file, written out and dropped chunk by chunk, keeps every byte") {
    // Over the size from which written chunks are waited for and dropped, and not a whole number
    // of chunks: the tail at the end goes the same way.
    Tree t;
    std::string data((std::size_t{65} << 20U) + 12345U, '\0');
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<char>((i * 31U) % 251U);
    }
    std::ofstream{t.from / "large.raw", std::ios::binary} << data;
    std::vector<TransferProgress> seen;
    const TransferResult result = t.run(
        TransferKind::copy, {"large.raw"},
        {.progress = [&](const TransferProgress& p) { seen.push_back(p); }, .resolve = nullptr});
    CHECK(result.errors.empty());
    CHECK(read_file(t.to / "large.raw") == data);
    REQUIRE_FALSE(seen.empty());
    CHECK(seen.back().bytes_done == data.size());
}

TEST_CASE("transfer: copied files waited for on the disk keep every byte and no descriptor") {
    // More files than may wait at once, and more bytes than may wait unwritten: both limits
    // make the copy wait for the oldest, and every descriptor kept for that is closed.
    const auto open_descriptors = [] {
        return std::ranges::distance(fs::directory_iterator{"/proc/self/fd"});
    };
    Tree t;
    fs::create_directories(t.from / "many");
    for (int i = 0; i < 300; ++i) {
        std::ofstream{t.from / "many" / std::format("f{}", i)} << i;
    }
    const std::string chunk((std::size_t{15} << 20U) + 7U, 'x');
    for (int i = 0; i < 5; ++i) {
        std::ofstream{t.from / "many" / std::format("big{}", i), std::ios::binary} << chunk;
    }
    const auto before = open_descriptors();
    const TransferResult result = t.run(TransferKind::copy, {"many"});
    CHECK(result.errors.empty());
    CHECK(open_descriptors() == before);
    CHECK(listing(t.to / "many").size() == 305);
    CHECK(read_file(t.to / "many" / "f299") == "299");
    CHECK(read_file(t.to / "many" / "big4") == chunk);
}

TEST_CASE("transfer: loose files copied at once, each with its sidecars, in the order asked") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);
    Names names;
    for (int i = 0; i < 120; ++i) {
        const std::string photo = std::format("P{:03}.ORF", i);
        std::ofstream{from / photo} << std::string(std::size_t{4096} + (std::size_t(i) * 97U),
                                                   static_cast<char>('a' + (i % 26)));
        if (i % 3 == 0) {
            std::ofstream{from / (photo + ".xmp")} << "sidecar of " << photo;
        }
        names.push_back(photo);
    }
    std::ranges::reverse(names);  // not the folder's order
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                             .source = from,
                                                             .names = names,
                                                             .destination = to,
                                                             .force_copy = false,
                                                             .threads = 8},
                                                            {}, {});
    CHECK(result.errors.empty());
    CHECK(result.placed == names);
    REQUIRE(result.items.size() == names.size());
    CHECK(result.items.front().to == to / names.front());
    CHECK(listing(to).size() == 160);  // 120 photos, 40 sidecars
    for (int i = 0; i < 120; i += 7) {
        const std::string photo = std::format("P{:03}.ORF", i);
        CHECK(read_file(to / photo) == read_file(from / photo));
    }
    CHECK(read_file(to / "P099.ORF.xmp") == "sidecar of P099.ORF");
    CHECK(result.files_done == 160);
}

TEST_CASE("transfer: a name kept for one file still being copied is not given to another") {
    // "x" is there: the new "x" becomes "x 2" while it is copied; "x 2" then finds its name
    // taken although nothing is on the disk yet, and becomes "x 2 2".
    Tree t;
    std::ofstream{t.from / "x"} << std::string(std::size_t{1} << 20U, 'x');
    std::ofstream{t.from / "x 2"} << "the second";
    std::ofstream{t.to / "x"} << "there before";
    Answer answer{.resolution = Resolution::keep_both};
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                             .source = t.from,
                                                             .names = {"x", "x 2"},
                                                             .destination = t.to,
                                                             .force_copy = false,
                                                             .threads = 8},
                                                            {}, answer.callbacks());
    CHECK(result.errors.empty());
    CHECK(answer.asked == 2);
    CHECK(result.placed == Names{"x 2", "x 2 2"});
    CHECK(read_file(t.to / "x") == "there before");
    CHECK(fs::file_size(t.to / "x 2") == std::size_t{1} << 20U);
    CHECK(read_file(t.to / "x 2 2") == "the second");
}

TEST_CASE("transfer: conflicts are asked; replace, skip, keep both, cancel") {
    Tree t;
    std::ofstream{t.to / "notes.txt"} << "old notes";
    std::ofstream{t.to / "P1.ORF.xmp"} << "someone else's sidecar";
    Answer skip{.resolution = Resolution::skip};
    TransferResult result = t.run(TransferKind::copy, {"notes.txt", "P1.ORF"}, skip.callbacks());
    CHECK(skip.asked == 2);  // P1.ORF too: its sidecar's name is taken
    CHECK(result.placed.empty());
    CHECK(read_file(t.to / "notes.txt") == "old notes");

    Answer both{.resolution = Resolution::keep_both};
    result = t.run(TransferKind::copy, {"notes.txt", "P1.ORF"}, both.callbacks());
    CHECK(result.placed == Names{"notes 2.txt", "P1 2.ORF"});
    CHECK(read_file(t.to / "P1 2.ORF.xmp") == "P1.ORF.xmp");  // the sidecars follow the new name
    CHECK(read_file(t.to / "P1 2_01.ORF.xmp") == "P1_01.ORF.xmp");
    std::ofstream{t.from / "backup.tar.gz"} << "new";
    std::ofstream{t.to / "backup.tar.gz"} << "old";
    result = t.run(TransferKind::copy, {"backup.tar.gz"}, both.callbacks());
    CHECK(result.placed == Names{"backup 2.tar.gz"});  // the number before the whole extension

    Answer replace{.resolution = Resolution::replace};
    result = t.run(TransferKind::copy, {"notes.txt", "P1.ORF"}, replace.callbacks());
    CHECK(result.errors.empty());
    CHECK(read_file(t.to / "notes.txt") == "notes.txt");
    CHECK(read_file(t.to / "P1.ORF.xmp") == "P1.ORF.xmp");

    Answer cancel{.resolution = Resolution::cancel};
    result = t.run(TransferKind::copy, {"notes.txt", "Trip"}, cancel.callbacks());
    CHECK(result.cancelled);
    CHECK_FALSE(fs::exists(t.to / "Trip"));  // the next item never started
}

TEST_CASE("transfer: folders merge on replace; a file never replaces a folder") {
    Tree t;
    fs::create_directories(t.to / "Trip");
    std::ofstream{t.to / "Trip" / "a.jpg"} << "old";
    std::ofstream{t.to / "Trip" / "mine.jpg"} << "mine";
    Answer replace{.resolution = Resolution::replace};
    TransferResult result = t.run(TransferKind::copy, {"Trip"}, replace.callbacks());
    CHECK(result.errors.empty());
    CHECK(listing(t.to / "Trip") == Names{"a.jpg", "deep", "mine.jpg"});
    CHECK(read_file(t.to / "Trip" / "a.jpg") == "Trip/a.jpg");

    fs::create_directories(t.to / "x");
    fs::rename(t.to / "x", t.to / "link");  // a folder where the link would go
    result = t.run(TransferKind::copy, {"link"}, replace.callbacks());
    REQUIRE(result.errors.size() == 1);
    CHECK(result.errors.front() == "link: a folder has its name; a file does not replace a folder");
    CHECK(fs::is_directory(t.to / "link"));
}

TEST_CASE("transfer: inside a merge each taken file is asked; photos keep their sidecars") {
    for (const std::size_t threads : {std::size_t{1}, std::size_t{8}}) {
        for (const bool between_disks : {false, true}) {
            CAPTURE(threads);
            CAPTURE(between_disks);
            Tree t;
            for (const char* name : {"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp"}) {
                fs::copy_file(t.from / name, t.from / "Trip" / name);
            }
            fs::create_directories(t.to / "Trip" / "deep");
            std::ofstream{t.to / "Trip" / "P1.ORF"} << "old P1";
            std::ofstream{t.to / "Trip" / "deep" / "b.jpg"} << "old b";
            std::ofstream{t.to / "Trip" / "deep" / "mine.jpg"} << "mine";
            std::vector<std::string> asked;
            const TransferCallbacks callbacks{
                .progress = nullptr, .resolve = [&](const Conflict& conflict) {
                    asked.push_back(
                        (conflict.destination / conflict.name).lexically_relative(t.to).string());
                    if (conflict.name == "Trip") {
                        return Resolution::replace;  // merge
                    }
                    return conflict.name == "P1.ORF" ? Resolution::keep_both : Resolution::replace;
                }};
            const TransferResult result = nordend::fs::run_transfer(
                {.kind = between_disks ? TransferKind::move : TransferKind::copy,
                 .source = t.from,
                 .names = {"Trip"},
                 .destination = t.to,
                 .force_copy = between_disks,
                 .threads = threads},
                {}, callbacks);
            CHECK(result.errors.empty());
            // Trip itself, then its files only: deep merged without a question.
            CHECK(asked == Names{"Trip", "Trip/P1.ORF", "Trip/deep/b.jpg"});
            CHECK(listing(t.to / "Trip") ==
                  Names{"P1 2.ORF", "P1 2.ORF.xmp", "P1 2_01.ORF.xmp", "P1.ORF", "a.jpg", "deep"});
            CHECK(read_file(t.to / "Trip" / "P1.ORF") == "old P1");
            CHECK(read_file(t.to / "Trip" / "P1 2.ORF.xmp") == "P1.ORF.xmp");
            CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
            CHECK(read_file(t.to / "Trip" / "deep" / "mine.jpg") == "mine");
            CHECK(result.placed == Names{"Trip"});
            CHECK(result.replaced == 1);  // deep/b.jpg
            // What an undo takes away: what was not there before, never the folders that were.
            std::vector<std::string> made;
            made.reserve(result.items.size());
            for (const PlacedItem& item : result.items) {
                made.push_back(item.to.lexically_relative(t.to).string());
            }
            std::ranges::sort(made);
            CHECK(made == Names{"Trip/P1 2.ORF", "Trip/a.jpg"});
            if (between_disks) {
                CHECK_FALSE(fs::exists(t.from / "Trip"));  // all of it moved
            }
        }
    }
}

TEST_CASE("transfer: a copy into its own folder keeps both by itself") {
    Tree t;
    Answer never{.resolution = Resolution::cancel};
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                             .source = t.from,
                                                             .names = {"P1.ORF", "Trip"},
                                                             .destination = t.from},
                                                            {}, never.callbacks());
    CHECK(never.asked == 0);
    CHECK(result.placed == Names{"P1 2.ORF", "Trip 2"});
    CHECK(fs::exists(t.from / "P1 2.ORF.xmp"));
    CHECK(fs::exists(t.from / "Trip 2" / "deep" / "b.jpg"));
}

TEST_CASE(
    "transfer: a folder reached through a link is followed, the links copied into it are not") {
    Tree t;
    const fs::path pictures = t.dir.path / "Pictures";  // a ~/Pictures on another disk
    fs::create_directory_symlink(t.to, pictures);
    const auto into = [&t](TransferKind kind, Names names, const fs::path& destination) {
        return nordend::fs::run_transfer(
            {.kind = kind, .source = t.from, .names = std::move(names), .destination = destination},
            {}, {});
    };
    TransferResult result = into(TransferKind::copy, {"P1.ORF", "link"}, pictures);
    CHECK(result.refused.empty());
    CHECK(result.placed == Names{"P1.ORF", "link"});
    CHECK(listing(t.to) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "link"});
    CHECK(fs::read_symlink(t.to / "link") == "notes.txt");
    CHECK(fs::is_symlink(pictures));

    result = into(TransferKind::move, {"notes.txt"}, pictures);
    CHECK(result.refused.empty());
    CHECK(read_file(t.to / "notes.txt") == "notes.txt");
    CHECK_FALSE(fs::exists(t.from / "notes.txt"));

    // Through a link, a folder inside the one copied is still inside it.
    fs::create_directory_symlink(t.from / "Trip" / "deep", t.dir.path / "Deep");
    result = into(TransferKind::copy, {"Trip"}, t.dir.path / "Deep");
    CHECK(result.refused == "Cannot copy Trip into itself");

    // A link that leads nowhere is not a folder.
    fs::create_symlink(t.dir.path / "gone", t.dir.path / "Gone");
    result = into(TransferKind::copy, {"P1.ORF"}, t.dir.path / "Gone");
    CHECK(result.refused == std::format("{} is not a folder", (t.dir.path / "Gone").string()));
}

TEST_CASE("transfer: a move out of a folder reached through a link is a rename on its disk") {
    std::string pattern = "/dev/shm/nordend-test-XXXXXX";
    if (mkdtemp(pattern.data()) == nullptr) {
        MESSAGE("no /dev/shm: skipped");
        return;
    }
    const Removed other_disk{fs::path{pattern}};
    const TempDir here;
    if (stat_of(other_disk.path).st_dev == stat_of(here.path).st_dev) {
        MESSAGE("/dev/shm on the same file system as the temporary folder: skipped");
        return;
    }
    fs::create_directories(other_disk.path / "from");
    fs::create_directories(other_disk.path / "to");
    std::ofstream{other_disk.path / "from" / "P1.ORF"} << "P1.ORF";
    const ino_t inode = stat_of(other_disk.path / "from" / "P1.ORF").st_ino;
    fs::create_directory_symlink(other_disk.path / "from", here.path / "Camera");

    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                             .source = here.path / "Camera",
                                                             .names = {"P1.ORF"},
                                                             .destination = other_disk.path / "to"},
                                                            {}, {});
    CHECK(result.refused.empty());
    CHECK(result.errors.empty());
    CHECK(stat_of(other_disk.path / "to" / "P1.ORF").st_ino == inode);  // renamed, not copied
}

TEST_CASE("transfer: refused before anything moves") {
    Tree t;
    TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                       .source = t.from,
                                                       .names = {"Trip"},
                                                       .destination = t.from / "Trip" / "deep"},
                                                      {}, {});
    CHECK(result.refused == "Cannot copy Trip into itself");
    CHECK(listing(t.from / "Trip" / "deep") == Names{"b.jpg"});

    // A sparse file 1 GiB larger than the free space: its size counts, so it does not fit. Not a
    // fixed huge size: ext4 refuses files over 16 TiB, tmpfs does not.
    {
        std::ofstream{t.from / "huge.raw"};
    }
    fs::resize_file(t.from / "huge.raw",
                    fs::space(t.to).available + (std::uintmax_t{1} << 30U));  // no blocks
    result = t.run(TransferKind::copy, {"huge.raw"});
    CHECK(result.refused.starts_with("Not enough space: "));
    CHECK(listing(t.to).empty());
}

TEST_CASE("transfer: cancelled halfway, nothing half-written is left") {
    Tree t;
    {
        std::ofstream big{t.from / "big.bin"};
        const std::string block(1 << 20, 'x');
        for (int i = 0; i < 40; ++i) {
            big << block;  // 40 MB: five pieces of 8 MB
        }
    }
    const CancelToken token;
    const TransferResult result = t.run(TransferKind::move, {"big.bin", "Trip"},
                                        {.progress =
                                             [&](const TransferProgress& progress) {
                                                 if (progress.bytes_done > 0) {
                                                     token.cancel();  // after the first piece
                                                 }
                                             },
                                         .resolve = nullptr},
                                        true, token);
    CHECK(result.cancelled);
    CHECK(listing(t.to).empty());                            // no temporary, no partial file
    CHECK(fs::file_size(t.from / "big.bin") == 40U << 20U);  // the source is whole
}

TEST_CASE("transfer: a folder's files go straight in; cancelled deep inside, nothing is left") {
    Tree t;
    {
        std::ofstream big{t.from / "Trip" / "deep" / "big.bin"};
        const std::string block(1 << 20, 'x');
        for (int i = 0; i < 40; ++i) {
            big << block;  // 40 MB: five pieces of 8 MB
        }
    }
    const CancelToken token;
    TransferResult result = t.run(TransferKind::copy, {"Trip"},
                                  {.progress =
                                       [&](const TransferProgress& progress) {
                                           if (progress.bytes_done > (1U << 20U)) {
                                               token.cancel();  // inside big.bin
                                           }
                                       },
                                   .resolve = nullptr},
                                  false, token);
    CHECK(result.cancelled);
    CHECK(listing(t.to).empty());  // the hidden folder went, with all in it

    // Whole: every name its own, no hidden temporary anywhere, the dates kept.
    const std::array<timespec, 2> times{timespec{.tv_sec = 1'200'000'000, .tv_nsec = 0},
                                        timespec{.tv_sec = 1'300'000'000, .tv_nsec = 0}};
    REQUIRE(utimensat(AT_FDCWD, (t.from / "Trip" / "deep").c_str(), times.data(), 0) == 0);
    result = t.run(TransferKind::copy, {"Trip"});
    CHECK(result.errors.empty());
    Names names;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator{t.to}) {
        names.push_back(fs::relative(entry.path(), t.to).string());
    }
    std::ranges::sort(names);
    CHECK(names ==
          Names{"Trip", "Trip/a.jpg", "Trip/deep", "Trip/deep/b.jpg", "Trip/deep/big.bin"});
    CHECK(fs::file_size(t.to / "Trip" / "deep" / "big.bin") == 40U << 20U);
    CHECK(stat_of(t.to / "Trip" / "deep").st_mtim.tv_sec == 1'300'000'000);
}

TEST_CASE("transfer: a folder's move between disks that stops loses nothing") {
    Tree t;
    for (int i = 0; i < 20; ++i) {
        std::ofstream{t.from / "Trip" / "deep" / std::format("{:02}.txt", i)} << i;
    }
    fs::create_symlink("a.jpg", t.from / "Trip" / "link");
    const auto tree = [](const fs::path& top) {
        std::map<std::string, std::string> all;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator{top}) {
            std::string holds;
            if (entry.is_symlink()) {
                holds = fs::read_symlink(entry.path()).string();
            } else if (entry.is_regular_file()) {
                holds = read_file(entry.path());
            }
            all.emplace(entry.path().lexically_relative(top).string(), std::move(holds));
        }
        return all;
    };
    const std::map<std::string, std::string> before = tree(t.from);

    SUBCASE("cancelled at any file") {
        for (const std::uint64_t after : {1U, 5U, 12U, 23U}) {
            CAPTURE(after);
            const CancelToken token;
            const TransferResult result = t.run(TransferKind::move, {"Trip"},
                                                {.progress =
                                                     [&](const TransferProgress& progress) {
                                                         if (progress.files_done >= after) {
                                                             token.cancel();
                                                         }
                                                     },
                                                 .resolve = nullptr},
                                                true, token);
            CHECK(result.cancelled);
            CHECK(tree(t.from) == before);
            CHECK(listing(t.to).empty());
        }
    }
    SUBCASE("its name was taken meanwhile") {
        const TransferResult result = t.run(TransferKind::move, {"Trip"},
                                            {.progress =
                                                 [&](const TransferProgress& progress) {
                                                     if (progress.files_done == 3) {
                                                         fs::create_directory(t.to / "Trip");
                                                     }
                                                 },
                                             .resolve = nullptr},
                                            true);
        CHECK(result.errors.size() == 1);
        CHECK(result.items.empty());
        CHECK(tree(t.from) == before);
        CHECK(listing(t.to) == Names{"Trip"});
        CHECK(fs::is_empty(t.to / "Trip"));
    }
    SUBCASE("a file written to after it was copied stays") {
        fs::path table{"/proc/self/mountinfo"};
        const TempDir elsewhere;
        SUBCASE("local") {}
        SUBCASE("on a share") { table = table_of(elsewhere.path, t.from, "nfs4"); }
        const TransferResult result =
            t.run(TransferKind::move, {"Trip"},
                  {.progress =
                       [&](const TransferProgress& progress) {
                           if (progress.files_done == 23) {
                               std::ofstream{t.from / "Trip" / "deep" / "07.txt"} << "newer";
                           }
                       },
                   .resolve = nullptr},
                  true, {}, table);
        CHECK(result.errors.size() == 1);
        CHECK(result.items.size() == 1);
        CHECK(read_file(t.from / "Trip" / "deep" / "07.txt") == "newer");
        CHECK(listing(t.from / "Trip") == Names{"deep"});
        CHECK(listing(t.from / "Trip" / "deep") == Names{"07.txt"});
        CHECK(tree(t.to / "Trip").size() == 24);
    }
    SUBCASE("one replaced by another of the same size and date stays") {
        const fs::path file = t.from / "Trip" / "deep" / "17.txt";
        fs::path table{"/proc/self/mountinfo"};
        const TempDir elsewhere;
        SUBCASE("local") {}
        SUBCASE("on a share") { table = table_of(elsewhere.path, t.from, "nfs4"); }
        const TransferResult result =
            t.run(TransferKind::move, {"Trip"},
                  {.progress =
                       [&](const TransferProgress& progress) {
                           if (progress.files_done == 23) {
                               const struct stat info = stat_of(file);
                               std::ofstream{file} << "71";
                               const std::array<timespec, 2> times{info.st_atim, info.st_mtim};
                               REQUIRE(utimensat(AT_FDCWD, file.c_str(), times.data(), 0) == 0);
                           }
                       },
                   .resolve = nullptr},
                  true, {}, table);
        CHECK(result.errors.size() == 1);
        CHECK(read_file(file) == "71");
        CHECK(read_file(t.to / "Trip" / "deep" / "17.txt") == "17");
        CHECK(listing(t.from / "Trip" / "deep") == Names{"17.txt"});
    }
    SUBCASE("a file added meanwhile stays, and the move can be undone") {
        const TransferResult result = t.run(TransferKind::move, {"Trip"},
                                            {.progress =
                                                 [&](const TransferProgress& progress) {
                                                     if (progress.files_done == 23) {
                                                         std::ofstream{t.from / "Trip" / "new"};
                                                     }
                                                 },
                                             .resolve = nullptr},
                                            true);
        CHECK(result.errors.size() == 1);
        CHECK(result.items.size() == 1);
        CHECK(listing(t.from / "Trip") == Names{"new"});
        CHECK(tree(t.to / "Trip").size() == 24);
    }
    SUBCASE("two links to one file") {
        fs::create_hard_link(t.from / "Trip" / "a.jpg", t.from / "Trip" / "same.jpg");
        const TransferResult result = t.run(TransferKind::move, {"Trip"}, {}, true);
        CHECK(result.errors.empty());
        CHECK_FALSE(fs::exists(t.from / "Trip"));
        CHECK(read_file(t.to / "Trip" / "same.jpg") == "Trip/a.jpg");
    }
    SUBCASE("whole") {
        const TransferResult result = t.run(TransferKind::move, {"Trip"}, {}, true);
        CHECK(result.errors.empty());
        CHECK(result.items.size() == 1);
        CHECK_FALSE(fs::exists(t.from / "Trip"));
        CHECK(tree(t.to).at("Trip/deep/07.txt") == "7");
    }
}

TEST_CASE("transfer: a folder moved between disks: what did not arrive stays, with its folders") {
    if (geteuid() == 0) {
        return;  // root reads anything
    }
    for (const std::size_t threads : {std::size_t{1}, std::size_t{8}}) {
        CAPTURE(threads);
        Tree t;
        for (int i = 0; i < 40; ++i) {
            t.dir.write(std::format("from/Trip/deep/n{:02}.jpg", i), std::format("photo {}", i));
        }
        const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
        std::ofstream{locked} << "unreadable";
        fs::permissions(locked, fs::perms::none);
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = t.from,
                                                                 .names = {"Trip"},
                                                                 .destination = t.to,
                                                                 .force_copy = true,
                                                                 .threads = threads},
                                                                {}, {});
        fs::permissions(locked, fs::perms::owner_all);
        REQUIRE(result.errors.size() == 1);
        CHECK(result.errors.front() == "Trip/deep/locked.jpg: Permission denied");
        // Everything else arrived and left; the file that did not stays, with its folders.
        CHECK(listing(t.to / "Trip" / "deep").size() == 41);  // b.jpg and the 40
        CHECK(listing(t.from / "Trip") == Names{"deep"});
        CHECK(listing(t.from / "Trip" / "deep") == Names{"locked.jpg"});
        CHECK(result.files_done == 42);  // a.jpg, b.jpg, the 40
    }
}

TEST_CASE("transfer: a folder without write permission gives errors, not a crash") {
    if (geteuid() == 0) {
        return;
    }
    Tree t;
    fs::permissions(t.to, fs::perms::owner_read | fs::perms::owner_exec);
    const TransferResult result = t.run(TransferKind::copy, {"notes.txt", "Trip"});
    fs::permissions(t.to, fs::perms::owner_all);
    REQUIRE(result.errors.size() == 2);
    CHECK(result.errors.front() == "notes.txt: Permission denied");
    CHECK(result.placed.empty());
}

TEST_CASE("transfer queue: progress, a question answered later, the result") {
    Tree t;
    std::ofstream{t.to / "notes.txt"} << "old";
    EventLoop loop;
    int progress_seen = 0;
    std::optional<std::function<void(Resolution)>> answer;
    std::optional<TransferResult> done;
    TransferQueue queue{
        loop,
        [&](TransferId /*id*/, const TransferRequest& /*request*/,
            const TransferProgress& /*progress*/) { ++progress_seen; },
        [&](const Conflict& conflict, std::function<void(Resolution)> reply) {
            CHECK(conflict.name == "notes.txt");
            answer = std::move(reply);
        },
        [&](TransferId /*id*/, const TransferRequest& request, const TransferResult& result) {
            CHECK(request.names == Names{"notes.txt", "Trip"});
            done = result;
        }};
    queue.submit({.kind = TransferKind::copy,
                  .source = t.from,
                  .names = {"notes.txt", "Trip"},
                  .destination = t.to});
    CHECK(queue.pending() == 1);
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));
    CHECK_FALSE(done.has_value());  // waiting for the answer
    answer.value_or(std::function<void(Resolution)>{})(Resolution::keep_both);
    REQUIRE(run_until(loop, [&] { return done.has_value(); }));
    CHECK(queue.pending() == 0);
    CHECK(done.value_or(TransferResult{}).placed == Names{"notes 2.txt", "Trip"});
    CHECK(progress_seen > 0);

    // Gone while a question waits: the transfer is cancelled and the thread joins.
    answer.reset();
    auto second = std::make_unique<TransferQueue>(
        loop, nullptr,
        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
            answer = std::move(reply);
        },
        nullptr);
    second->submit({.kind = TransferKind::copy,
                    .source = t.from,
                    .names = {"notes.txt"},
                    .destination = t.to});
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));
    second.reset();
    answer.value_or(std::function<void(Resolution)>{})(Resolution::replace);  // too late
    CHECK(read_file(t.to / "notes.txt") == "old");
}

TEST_CASE("transfer queue: a link request runs and reports like the others") {
    Tree t;
    EventLoop loop;
    std::optional<TransferResult> done;
    TransferQueue queue{
        loop, nullptr, nullptr,
        [&](TransferId /*id*/, const TransferRequest& request, const TransferResult& result) {
            CHECK(request.kind == TransferKind::link);
            done = result;
        }};
    queue.submit(
        {.kind = TransferKind::link, .source = t.from, .names = {"P1.ORF"}, .destination = t.to});
    REQUIRE(run_until(loop, [&] { return done.has_value(); }));
    CHECK(done.value_or(TransferResult{}).placed == Names{"P1.ORF"});
    CHECK(fs::read_symlink(t.to / "P1.ORF") == "../from/P1.ORF");
    CHECK(listing(t.to) == Names{"P1.ORF"});  // the sidecars stay with the photo
}

TEST_CASE("transfer queue: cancelling a queued job leaves the running one and later jobs alone") {
    Tree t;
    std::ofstream{t.to / "notes.txt"} << "old";
    const fs::path to2 = t.dir.path / "to2";
    const fs::path to3 = t.dir.path / "to3";
    fs::create_directories(to2);
    fs::create_directories(to3);

    EventLoop loop;
    std::optional<std::function<void(Resolution)>> answer;
    std::vector<std::pair<TransferId, TransferResult>> finished;
    TransferQueue queue{loop, nullptr,
                        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
                            answer = std::move(reply);
                        },
                        [&](TransferId id, const TransferRequest& /*request*/,
                            const TransferResult& result) { finished.emplace_back(id, result); }};
    const TransferId id1 = queue.submit({.kind = TransferKind::copy,
                                         .source = t.from,
                                         .names = {"notes.txt"},
                                         .destination = t.to});
    const TransferId id2 = queue.submit(
        {.kind = TransferKind::copy, .source = t.from, .names = {"P1.ORF"}, .destination = to2});
    const TransferId id3 = queue.submit(
        {.kind = TransferKind::copy, .source = t.from, .names = {"Trip"}, .destination = to3});
    CHECK(queue.pending() == 3);
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));

    // Cancel job 2 while job 1 waits on its conflict: job 2 completes cancelled at once, job 1
    // and job 3 stay intact.
    CHECK(queue.cancel(id2));
    CHECK_FALSE(queue.cancel(id2));
    CHECK_FALSE(queue.cancel(999999));
    REQUIRE(run_until(loop, [&] { return finished.size() == 1; }));
    CHECK(finished.at(0).first == id2);
    CHECK(finished.at(0).second.cancelled);
    CHECK(queue.pending() == 2);
    CHECK(listing(to2).empty());

    answer.value_or(std::function<void(Resolution)>{})(Resolution::keep_both);
    REQUIRE(run_until(loop, [&] { return finished.size() == 3; }));
    CHECK(queue.pending() == 0);
    CHECK(finished.at(1).first == id1);
    CHECK_FALSE(finished.at(1).second.cancelled);
    CHECK(finished.at(2).first == id3);
    CHECK_FALSE(finished.at(2).second.cancelled);
    CHECK(listing(to2).empty());
    CHECK(listing(to3) == Names{"Trip"});
}

TEST_CASE("transfer queue: pause stops work until resumed, and cancel or destruction wakes it") {
    Tree t;
    std::ofstream{t.to / "notes.txt"} << "old";
    const fs::path to2 = t.dir.path / "to2";
    fs::create_directories(to2);

    EventLoop loop;
    std::optional<std::function<void(Resolution)>> answer;
    std::vector<std::pair<TransferId, TransferResult>> finished;
    TransferQueue queue{loop, nullptr,
                        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
                            answer = std::move(reply);
                        },
                        [&](TransferId id, const TransferRequest& /*request*/,
                            const TransferResult& result) { finished.emplace_back(id, result); }};
    const TransferId id1 = queue.submit({.kind = TransferKind::copy,
                                         .source = t.from,
                                         .names = {"notes.txt"},
                                         .destination = t.to});
    const TransferId id2 = queue.submit(
        {.kind = TransferKind::copy, .source = t.from, .names = {"P1.ORF"}, .destination = to2});
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));

    // Pause before letting job 1 finish: job 1 stops after its conflict is answered or job 2
    // stays queued until resumed.
    queue.pause();
    CHECK(queue.paused());
    answer.value_or(std::function<void(Resolution)>{})(Resolution::skip);
    REQUIRE(run_until(loop, [&] { return finished.size() == 1; }));
    CHECK(finished.at(0).first == id1);
    // Give the worker thread a moment: while paused, job 2 must not run.
    const auto hold = loop.add_timer(50ms, 0ms, [&loop] { loop.quit(0); });
    loop.run();
    loop.remove(hold);
    CHECK(finished.size() == 1);
    CHECK(listing(to2).empty());
    CHECK(queue.paused());

    queue.resume();
    CHECK_FALSE(queue.paused());
    REQUIRE(run_until(loop, [&] { return finished.size() == 2; }));
    CHECK(finished.at(1).first == id2);
    CHECK_FALSE(finished.at(1).second.cancelled);
    CHECK(listing(to2) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp"});

    // Cancelling while paused wakes the paused transfer and clears pause once the queue empties.
    const fs::path big_dir = t.dir.path / "big";
    const fs::path big_to = t.dir.path / "big_to";
    fs::create_directories(big_dir);
    fs::create_directories(big_to);
    std::ofstream{big_to / "a.txt"} << "taken";
    std::ofstream{big_dir / "a.txt"} << "fresh";
    std::ofstream{big_dir / "b.txt"} << "second";
    answer.reset();
    finished.clear();
    const TransferId id3 = queue.submit({.kind = TransferKind::copy,
                                         .source = big_dir,
                                         .names = {"a.txt", "b.txt"},
                                         .destination = big_to});
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));
    queue.pause();
    answer.value_or(std::function<void(Resolution)>{})(Resolution::skip);
    // Cancel wakes b.txt (or the paused loop) immediately.
    CHECK(queue.cancel(id3));
    REQUIRE(run_until(loop, [&] { return finished.size() == 1; }));
    CHECK(finished.at(0).first == id3);
    CHECK_FALSE(queue.paused());  // empty queue resets pause

    // Destroying a paused queue must not deadlock.
    const fs::path d_to = t.dir.path / "d_to";
    fs::create_directories(d_to);
    std::ofstream{d_to / "a.txt"} << "taken";
    answer.reset();
    auto owned = std::make_unique<TransferQueue>(
        loop, nullptr,
        [&](const Conflict& /*conflict*/, std::function<void(Resolution)> reply) {
            answer = std::move(reply);
        },
        nullptr);
    owned->submit({.kind = TransferKind::copy,
                   .source = big_dir,
                   .names = {"a.txt", "b.txt"},
                   .destination = d_to});
    REQUIRE(run_until(loop, [&] { return answer.has_value(); }));
    owned->pause();
    answer.value_or(std::function<void(Resolution)>{})(Resolution::skip);
    const auto before = std::chrono::steady_clock::now();
    owned.reset();
    CHECK(std::chrono::steady_clock::now() - before < 2s);
}

namespace {

// A mount table (/proc/self/mountinfo's format) in which folder stands for a mounted disk.
fs::path mount_table(const fs::path& in, const fs::path& folder) {
    const fs::path table = in / "mountinfo";
    std::ofstream{table} << "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
                         << "2 1 8:17 / " << fs::canonical(folder).string()
                         << " rw,nosuid - ext4 /dev/sdb1 rw\n";
    return table;
}

}  // namespace

TEST_CASE("transfer: a move between disks never carries a mounted disk's files off it") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = mount_table(elsewhere.path, t.from / "Trip" / "deep");
    TransferRequest request{.kind = TransferKind::move,
                            .source = t.from,
                            .names = {"notes.txt", "Trip"},
                            .destination = t.to,
                            .force_copy = true,
                            .mount_table = table};
    TransferResult result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused == std::format("“Trip” cannot be moved to another disk: a disk is mounted "
                                        "in it ({}). Unmount it first.",
                                        fs::canonical(t.from / "Trip" / "deep").string()));
    CHECK(listing(t.to).empty());  // all or nothing
    CHECK(fs::exists(t.from / "notes.txt"));
    CHECK(fs::exists(t.from / "Trip" / "deep" / "b.jpg"));

    // The folder itself mounted.
    mount_table(elsewhere.path, t.from / "Trip");
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused ==
          "“Trip” cannot be moved to another disk: a disk is mounted there. "
          "Unmount it first.");
    CHECK(listing(t.to).empty());

    // A photo's sidecar mounted.
    std::ofstream{t.from / "P1.ORF"} << "photo";
    std::ofstream{t.from / "P1.ORF.xmp"} << "sidecar";
    mount_table(elsewhere.path, t.from / "P1.ORF.xmp");
    request.names = {"P1.ORF"};
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused ==
          "“P1.ORF” cannot be moved to another disk: a disk is mounted at its sidecar "
          "“P1.ORF.xmp”. Unmount it first.");
    CHECK(listing(t.to).empty());
    fs::remove(t.from / "P1.ORF");
    fs::remove(t.from / "P1.ORF.xmp");

    // The folder the items are in may be a disk of its own: moving off it is what a move does.
    mount_table(elsewhere.path, t.from);
    request.names = {"notes.txt"};
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused.empty());
    CHECK(listing(t.to) == Names{"notes.txt"});
    fs::rename(t.to / "notes.txt", t.from / "notes.txt");
    request.names = {"notes.txt", "Trip"};
    mount_table(elsewhere.path, t.from / "Trip" / "deep");

    // A copy takes what is there, as cp does; a move on one disk is a rename, the mount along.
    request.kind = TransferKind::copy;
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused.empty());
    CHECK(fs::exists(t.to / "Trip" / "deep" / "b.jpg"));
    CHECK(fs::exists(t.from / "Trip" / "deep" / "b.jpg"));
    fs::remove_all(t.to / "Trip");
    fs::remove(t.to / "notes.txt");
    request.kind = TransferKind::move;
    request.force_copy = false;
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused.empty());
    std::ranges::sort(result.placed);
    CHECK(result.placed == Names{"Trip", "notes.txt"});
    CHECK(fs::exists(t.to / "Trip" / "deep" / "b.jpg"));
}

TEST_CASE("transfer: nothing goes into a folder where fstab mounts something and nothing is") {
    Tree t;
    const TempDir elsewhere;
    const fs::path fstab = elsewhere.path / "fstab";
    std::ofstream{fstab} << "//nas/photos " << t.to.string() << " cifs nofail 0 0\n";
    fs::create_directories(t.to / "2026");
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        for (const fs::path& destination : {t.to, t.to / "2026"}) {
            CAPTURE(destination);
            const TransferRequest request{.kind = kind,
                                          .source = t.from,
                                          .names = {"notes.txt", "Trip"},
                                          .destination = destination,
                                          .fstab = fstab};
            const TransferResult result = nordend::fs::run_transfer(request, {}, {});
            CHECK(result.refused == std::format("//nas/photos is not mounted at {}: nothing was "
                                                "written there",
                                                t.to.string()));
            CHECK(listing(t.to) == Names{"2026"});
            CHECK(fs::exists(t.from / "notes.txt"));
        }
    }
}

TEST_CASE("transfer: pausing in PacedWriter::reserve does not hold the mutex for other copiers") {
    Tree t;
    const fs::path batch = t.from / "batch";
    fs::create_directories(batch);
    constexpr int file_count = 8;
    const std::string payload(4096, 'x');
    for (int i = 0; i < file_count; ++i) {
        std::ofstream{batch / std::format("f{}.bin", i)} << payload;
    }

    std::atomic<std::thread::id> walk_tid{};
    std::mutex state_mutex;
    std::condition_variable state_cv;
    std::unordered_map<std::thread::id, int> copier_checks;
    std::optional<std::thread::id> paused_copier;
    bool release_paused = false;
    std::size_t files_done = 0;

    TransferRequest request{
        .kind = TransferKind::copy,
        .source = t.from,
        .names = {"batch"},
        .destination = t.to,
        .threads = 2,
    };
    TransferCallbacks callbacks{
        .progress =
            [&](const nordend::fs::TransferProgress& progress) {
                {
                    const std::scoped_lock lock{state_mutex};
                    files_done = progress.files_done;
                }
                state_cv.notify_all();
            },
        .resolve = {},
        .wait_if_paused =
            [&] {
                const std::thread::id me = std::this_thread::get_id();
                if (me == walk_tid.load()) {
                    return;
                }
                std::unique_lock lock{state_mutex};
                const int seen = ++copier_checks[me];
                // On a copier thread: check 1 is Engine::copier() before job.work(), check 2 is
                // PacedWriter::reserve(). Hold the first copier thread there and verify the other
                // copier keeps finishing files through PacedWriter without blocking on mutex_.
                if (seen == 2 && !paused_copier) {
                    paused_copier = me;
                    state_cv.notify_all();
                    state_cv.wait(lock, [&] { return release_paused; });
                }
            },
    };

    TransferResult result;
    std::thread worker([&] {
        walk_tid.store(std::this_thread::get_id());
        result = nordend::fs::run_transfer(request, {}, callbacks);
    });

    {
        std::unique_lock lock{state_mutex};
        const bool other_progressed = state_cv.wait_for(
            lock, 5s, [&] { return paused_copier.has_value() && files_done >= 1; });
        CHECK(other_progressed);
        release_paused = true;
    }
    state_cv.notify_all();
    worker.join();

    CHECK(result.errors.empty());
    CHECK_FALSE(result.cancelled);
    CHECK(listing(t.to / "batch").size() == static_cast<std::size_t>(file_count));
}

namespace {

fs::path rclone_table(const fs::path& in, const fs::path& folder) {
    return table_of(in, folder, "fuse.rclone");
}

TransferRequest rclone_request(Tree& t, const fs::path& table, TransferKind kind, Names names) {
    return {.kind = kind,
            .source = t.from,
            .names = std::move(names),
            .destination = t.to,
            .mount_table = table};
}

}  // namespace

TEST_CASE("transfer: onto rclone, items go under their own names at once and cannot be undone") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = rclone_table(elsewhere.path, t.to);
    const TransferResult result = nordend::fs::run_transfer(
        rclone_request(t, table, TransferKind::copy, {"P1.ORF", "Trip", "link"}), {}, {});
    CHECK(result.errors.empty());
    CHECK(result.no_undo);
    CHECK(listing(t.to) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "Trip", "link"});
    CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
    CHECK(fs::read_symlink(t.to / "link") == "notes.txt");

    // Anywhere else, as always.
    const TransferResult local = t.run(TransferKind::copy, {"notes.txt"});
    CHECK_FALSE(local.no_undo);
}

TEST_CASE("transfer: onto rclone, a cancelled copy stays where it is and is said to") {
    Tree t;
    {
        std::ofstream big{t.from / "big.bin"};
        const std::string block(1 << 20, 'x');
        for (int i = 0; i < 40; ++i) {
            big << block;  // 40 MB: five pieces of 8 MB
        }
    }
    const TempDir elsewhere;
    const fs::path table = rclone_table(elsewhere.path, t.to);
    const CancelToken token;
    const TransferResult result =
        nordend::fs::run_transfer(rclone_request(t, table, TransferKind::copy, {"big.bin"}), token,
                                  {.progress =
                                       [&](const TransferProgress& progress) {
                                           if (progress.bytes_done > 0) {
                                               token.cancel();
                                           }
                                       },
                                   .resolve = nullptr});
    CHECK(result.cancelled);
    CHECK(listing(t.to) == Names{"big.bin"});  // no temporary, nothing deleted
    REQUIRE(result.errors.size() == 1);
    CHECK(result.errors.front() ==
          std::format("big.bin: incomplete, left on the rclone mount at {}",
                      (t.to / "big.bin").string()));
}

TEST_CASE("transfer: onto rclone, no move and no file replaced; folders merge, names are kept") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = rclone_table(elsewhere.path, t.to);

    TransferRequest move = rclone_request(t, table, TransferKind::move, {"notes.txt"});
    move.force_copy = true;
    TransferResult result = nordend::fs::run_transfer(move, {}, {});
    CHECK(result.refused ==
          std::format("Cannot move into {}, an rclone mount: copy instead", t.to.string()));
    CHECK(listing(t.to).empty());
    CHECK(fs::exists(t.from / "notes.txt"));

    std::ofstream{t.to / "notes.txt"} << "there";
    fs::create_directories(t.to / "Trip");
    std::ofstream{t.to / "Trip" / "a.jpg"} << "there";
    Answer answer{.resolution = Resolution::replace};
    result = nordend::fs::run_transfer(
        rclone_request(t, table, TransferKind::copy, {"notes.txt", "Trip"}), {},
        answer.callbacks());
    CHECK(read_file(t.to / "notes.txt") == "there");
    CHECK(read_file(t.to / "Trip" / "a.jpg") == "there");
    CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");  // merged
    CHECK(result.errors == std::vector<std::string>{
                               "notes.txt: an rclone mount does not replace files: not copied",
                               "Trip/a.jpg: an rclone mount does not replace files: not copied"});

    answer.resolution = Resolution::keep_both;
    result = nordend::fs::run_transfer(rclone_request(t, table, TransferKind::copy, {"notes.txt"}),
                                       {}, answer.callbacks());
    CHECK(result.errors.empty());
    CHECK(read_file(t.to / "notes 2.txt") == "notes.txt");
}

TEST_CASE("transfer: on gvfs and kio-fuse mounts nothing is moved or replaced, only copied") {
    for (const std::string_view type : {"fuse.gvfsd-fuse", "fuse.kio-fuse"}) {
        CAPTURE(type);
        Tree t;
        const TempDir elsewhere;
        const fs::path table = table_of(elsewhere.path, t.to, type);
        const auto run = [&](TransferKind kind, Names names, Resolution resolution) {
            Answer answer{.resolution = resolution};
            return nordend::fs::run_transfer({.kind = kind,
                                              .source = t.from,
                                              .names = std::move(names),
                                              .destination = t.to,
                                              .mount_table = table},
                                             {}, answer.callbacks());
        };

        TransferResult result = run(TransferKind::move, {"notes.txt"}, Resolution::replace);
        CHECK(result.refused ==
              std::format("Cannot move to or from {}, a phone or network folder: copy instead",
                          t.to.string()));
        CHECK(read_file(t.from / "notes.txt") == "notes.txt");
        CHECK(listing(t.to).empty());

        std::ofstream{t.to / "notes.txt"} << "there";
        fs::create_directories(t.to / "Trip");
        std::ofstream{t.to / "Trip" / "a.jpg"} << "there";
        result = run(TransferKind::copy, {"notes.txt", "Trip"}, Resolution::replace);
        CHECK(result.errors.size() == 2);
        CHECK(result.no_undo);
        CHECK(read_file(t.to / "notes.txt") == "there");
        CHECK(read_file(t.to / "Trip" / "a.jpg") == "there");
        CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");  // merged

        result = run(TransferKind::copy, {"notes.txt"}, Resolution::keep_both);
        CHECK(result.errors.empty());
        CHECK(read_file(t.to / "notes 2.txt") == "notes.txt");
    }
}

TEST_CASE("transfer: nothing is moved off a gvfs mount onto another disk") {
    std::string pattern = "/dev/shm/nordend-test-XXXXXX";
    if (mkdtemp(pattern.data()) == nullptr) {
        MESSAGE("no /dev/shm: skipped");
        return;
    }
    const Removed phone{fs::path{pattern}};
    Tree t;
    if (stat_of(phone.path).st_dev == stat_of(t.to).st_dev) {
        MESSAGE("/dev/shm on the same file system as the temporary folder: skipped");
        return;
    }
    std::ofstream{phone.path / "a.txt"} << "a";
    const TempDir elsewhere;
    TransferRequest request{.kind = TransferKind::move,
                            .source = phone.path,
                            .names = {"a.txt"},
                            .destination = t.to,
                            .mount_table = table_of(elsewhere.path, phone.path, "fuse.gvfsd-fuse")};
    TransferResult result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.refused ==
          std::format("Cannot move to or from {}, a phone or network folder: copy instead",
                      phone.path.string()));
    CHECK(fs::exists(phone.path / "a.txt"));

    request.kind = TransferKind::copy;
    result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.errors.empty());
    CHECK_FALSE(result.no_undo);
    CHECK(read_file(t.to / "a.txt") == "a");
}

TEST_CASE("transfer: a file shorter than its device said is copied, and said to be") {
    const fs::path device = "/sys/kernel";  // its files give 4096 bytes as their size
    const std::string name = "uevent_seqnum";
    struct stat info{};
    if (::stat((device / name).c_str(), &info) != 0 || info.st_size < 4096) {
        MESSAGE("no sysfs: skipped");
        return;
    }
    Tree t;
    const TempDir elsewhere;
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = device,
                                   .names = {name},
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, device, "fuse.jmtpfs")},
                                  {}, {});
    CHECK(
        result.errors ==
        std::vector<std::string>{
            name + ": shorter than the device said: check the copy before deleting the original"});
    CHECK_FALSE(read_file(t.to / name).empty());

    fs::remove(t.to / name);  // read-only, as in sysfs
    std::ofstream{t.to / name} << "whole";
    REQUIRE(read_file(t.to / name) == "whole");
    const TransferResult replacing = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = device,
         .names = {name},
         .destination = t.to,
         .mount_table = table_of(elsewhere.path, device, "fuse.jmtpfs")},
        {}, {.progress = nullptr, .resolve = [](const Conflict& /*conflict*/) {
                 return Resolution::replace;
             }});
    CHECK(replacing.errors ==
          std::vector<std::string>{name + ": shorter than the device said: not replaced"});
    CHECK(read_file(t.to / name) == "whole");
    CHECK(std::distance(fs::directory_iterator{t.to}, fs::directory_iterator{}) == 1);
}

TEST_CASE("transfer: a move off rclone onto another disk cannot be undone") {
    std::string pattern = "/dev/shm/nordend-test-XXXXXX";
    if (mkdtemp(pattern.data()) == nullptr) {
        MESSAGE("no /dev/shm: skipped");
        return;
    }
    const Removed remote{fs::path{pattern}};
    Tree t;
    if (stat_of(remote.path).st_dev == stat_of(t.to).st_dev) {
        MESSAGE("/dev/shm on the same file system as the temporary folder: skipped");
        return;
    }
    std::ofstream{remote.path / "a.txt"} << "a";
    const TempDir elsewhere;
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = remote.path,
                                   .names = {"a.txt"},
                                   .destination = t.to,
                                   .mount_table = rclone_table(elsewhere.path, remote.path)},
                                  {}, {});
    CHECK(result.errors.empty());
    CHECK(read_file(t.to / "a.txt") == "a");
    CHECK_FALSE(fs::exists(remote.path / "a.txt"));
    CHECK(result.no_undo);
}

TEST_CASE("transfer: onto FAT, exFAT and NTFS, names they refuse get underscores at any depth") {
    for (const std::string_view type : {"vfat", "msdos", "exfat", "ntfs", "ntfs3", "fuseblk"}) {
        CAPTURE(type);
        Tree t;
        const TempDir elsewhere;
        fs::create_directories(t.from / "02:11" / "sub?");
        std::ofstream{t.from / "02:11" / "sub?" / "a<b>."} << "deep";
        std::ofstream{t.from / "x\t|\"*\\"} << "loose";
        std::ofstream{t.from / "end "} << "space";
        const TransferResult result =
            nordend::fs::run_transfer({.kind = TransferKind::copy,
                                       .source = t.from,
                                       .names = {"02:11", "x\t|\"*\\", "end ", "notes.txt"},
                                       .destination = t.to,
                                       .mount_table = table_of(elsewhere.path, t.to, type)},
                                      {}, {});
        CHECK(result.errors.empty());
        CHECK(result.renamed == 5);
        CHECK(result.placed == Names{"02_11", "x_____", "end_", "notes.txt"});
        CHECK(result.items.front() ==
              nordend::fs::PlacedItem{.from = t.from / "02:11", .to = t.to / "02_11"});
        CHECK(read_file(t.to / "02_11" / "sub_" / "a_b__") == "deep");
        CHECK(read_file(t.to / "x_____") == "loose");
    }

    Tree t;  // any other disk takes them as they are
    std::ofstream{t.from / "a:b"} << "same";
    const TransferResult result = t.run(TransferKind::copy, {"a:b"});
    CHECK(result.renamed == 0);
    CHECK(read_file(t.to / "a:b") == "same");
}

TEST_CASE("transfer: onto FAT, a changed name never takes another item's") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = table_of(elsewhere.path, t.to, "vfat");
    const Names names{"A_b.jpg", "a:b.jpg", "a?b.jpg", "a?b.jpg.xmp", "a?b_01.jpg.xmp"};
    fs::create_directories(t.from / "In");
    for (const std::string& name : names) {
        std::ofstream{t.from / name} << name;
        std::ofstream{t.from / "In" / name} << name;
    }
    Names all = names;
    all.emplace_back("In");
    TransferRequest request{.kind = TransferKind::move,
                            .source = t.from,
                            .names = all,
                            .destination = t.to,
                            .force_copy = true,
                            .mount_table = table};
    const TransferResult result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.errors.empty());
    CHECK(result.renamed == 8);
    CHECK_FALSE(fs::exists(t.from / "In"));
    for (const fs::path& folder : {t.to, t.to / "In"}) {
        CAPTURE(folder);
        CHECK(read_file(folder / "A_b.jpg") == "A_b.jpg");
        CHECK(read_file(folder / "a_b 2.jpg") == "a:b.jpg");
        CHECK(read_file(folder / "a_b 3.jpg") == "a?b.jpg");
        CHECK(read_file(folder / "a_b 3.jpg.xmp") == "a?b.jpg.xmp");
        CHECK(read_file(folder / "a_b 3_01.jpg.xmp") == "a?b_01.jpg.xmp");
    }
}

TEST_CASE("transfer: items of several folders go together, none replacing another") {
    for (const bool copies : {true, false}) {
        CAPTURE(copies);
        for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
            Tree t;
            for (const char* const folder : {"a", "b", "b/c"}) {
                fs::create_directories(t.from / folder);
                std::ofstream{t.from / folder / "x.jpg"} << folder;
                std::ofstream{t.from / folder / "x.jpg.xmp"} << folder << " xmp";
            }
            fs::create_directories(t.from / "a" / "Day");
            fs::create_directories(t.from / "b" / "Day");
            std::ofstream{t.from / "b" / "Day" / "in"} << "in";
            std::ofstream{t.to / "x.jpg"} << "old";
            int asked = 0;
            const TransferCallbacks replace{.progress = {},
                                            .resolve = [&asked](const Conflict& /*conflict*/) {
                                                ++asked;
                                                return Resolution::replace;
                                            }};
            const TransferResult result = t.run(kind,
                                                {"a/x.jpg", "b/x.jpg", "b/x.jpg.xmp", "b/c",
                                                 "b/c/x.jpg", "a/Day", "b/Day", "notes.txt"},
                                                replace, copies);
            CHECK(result.errors.empty());
            CHECK(asked == 1);  // the file that was there before, only
            CHECK(read_file(t.to / "x.jpg") == "a");
            CHECK(read_file(t.to / "x.jpg.xmp") == "a xmp");
            CHECK(read_file(t.to / "x 2.jpg") == "b");
            CHECK(read_file(t.to / "x 2.jpg.xmp") == "b xmp");
            CHECK(read_file(t.to / "c" / "x.jpg") == "b/c");
            CHECK(fs::is_empty(t.to / "Day"));
            CHECK(read_file(t.to / "Day 2" / "in") == "in");
            CHECK_FALSE(fs::exists(t.to / "x 3.jpg"));
            CHECK(std::ranges::contains(
                result.items,
                nordend::fs::PlacedItem{.from = t.from / "b" / "x.jpg", .to = t.to / "x 2.jpg"}));
            CHECK(fs::exists(t.from / "b" / "x.jpg") == (kind == TransferKind::copy));
        }
    }
}

TEST_CASE("transfer: a folder swapped for a link after the look at it leads nowhere") {
    for (const bool copies : {true, false}) {
        for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
            CAPTURE(copies);
            Tree t;
            const TempDir elsewhere;
            const fs::path& out = elsewhere.path;
            for (const fs::path& folder : {t.from / "a", t.from / "b", out}) {
                fs::create_directories(folder / "Day");
                for (const char* const name : {"x.jpg", "x.jpg.xmp", "Day/y"}) {
                    std::ofstream{folder / name} << folder.filename().string();
                }
            }
            fs::create_directories(t.to / "Day");
            const TransferCallbacks swap{
                .progress =
                    [&](const TransferProgress& /*progress*/) {
                        if (!fs::is_symlink(t.from / "b")) {
                            fs::rename(t.from / "b", t.from / "away");
                            fs::create_directory_symlink(out, t.from / "b");
                        }
                    },
                .resolve = [](const Conflict& /*conflict*/) { return Resolution::replace; }};
            const TransferResult result =
                t.run(kind, {"a/x.jpg", "b/x.jpg", "b/Day"}, swap, copies);
            CHECK(result.placed == Names{"x.jpg"});
            CHECK(result.errors.size() == 2);
            CHECK(listing(out) == Names{"Day", "x.jpg", "x.jpg.xmp"});
            CHECK(fs::exists(out / "Day" / "y"));
            CHECK(listing(t.from / "away") == Names{"Day", "x.jpg", "x.jpg.xmp"});
            CHECK(listing(t.to) == Names{"Day", "x.jpg", "x.jpg.xmp"});
            CHECK(fs::is_empty(t.to / "Day"));
        }
    }
}

TEST_CASE("transfer: a folder merged from below the source is known by its own path") {
    Tree t;
    fs::create_directories(t.from / "b" / "Day" / "in");
    std::ofstream{t.from / "b" / "Day" / "in" / "y"} << "y";
    fs::create_directories(t.to / "Day" / "in");
    Answer merge{.resolution = Resolution::replace};
    const TransferResult result = t.run(TransferKind::move, {"b/Day"}, merge.callbacks());
    CHECK(result.errors.empty());
    CHECK(result.items == std::vector{PlacedItem{.from = t.from / "b" / "Day" / "in" / "y",
                                                 .to = t.to / "Day" / "in" / "y"}});
}

TEST_CASE("transfer: an item moved to a folder it is in stays, and is not replaced") {
    Tree t;
    for (const char* const folder : {"a", "b"}) {
        fs::create_directories(t.from / folder);
        std::ofstream{t.from / folder / "x.jpg"} << folder;
    }
    const TransferCallbacks replace{.progress = {}, .resolve = [](const Conflict& /*conflict*/) {
                                        return Resolution::replace;
                                    }};
    const auto run = [&](TransferKind kind) {
        return nordend::fs::run_transfer({.kind = kind,
                                          .source = t.from,
                                          .names = {"b/x.jpg", "a/x.jpg"},
                                          .destination = t.from / "a"},
                                         {}, replace);
    };
    CHECK(run(TransferKind::copy).errors.empty());
    CHECK(read_file(t.from / "a" / "x.jpg") == "a");
    CHECK(read_file(t.from / "a" / "x 2.jpg") == "b");
    CHECK(read_file(t.from / "a" / "x 3.jpg") == "a");
    const TransferResult moved = run(TransferKind::move);
    CHECK(moved.errors.empty());
    CHECK(moved.items.size() == 1);
    CHECK(read_file(t.from / "a" / "x.jpg") == "a");
    CHECK(read_file(t.from / "a" / "x 4.jpg") == "b");
    CHECK_FALSE(fs::exists(t.from / "b" / "x.jpg"));
}

TEST_CASE("transfer: a folder that stays does not keep what was picked in it") {
    Tree t;
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                             .source = t.from,
                                                             .names = {"Trip/", "Trip/a.jpg"},
                                                             .destination = t.from},
                                                            {}, {});
    CHECK(result.errors.empty());
    CHECK(result.items.size() == 1);
    CHECK(fs::exists(t.from / "a.jpg"));
    CHECK_FALSE(fs::exists(t.from / "Trip" / "a.jpg"));
    CHECK(fs::exists(t.from / "Trip" / "deep" / "b.jpg"));
}

TEST_CASE("transfer: a merge does not replace an item picked in the destination") {
    for (const bool copies : {true, false}) {
        CAPTURE(copies);
        Tree t;
        for (const char* const folder : {"a", "b"}) {
            fs::create_directories(t.from / folder / "Day");
            std::ofstream{t.from / folder / "Day" / "x.jpg"} << folder;
        }
        const TransferCallbacks replace{
            .progress = {}, .resolve = [](const Conflict& /*c*/) { return Resolution::replace; }};
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = t.from,
                                                                 .names = {"b/Day", "a/Day/x.jpg"},
                                                                 .destination = t.from / "a",
                                                                 .force_copy = copies},
                                                                {}, replace);
        CHECK(result.errors.empty());
        CHECK(read_file(t.from / "a" / "x.jpg") == "a");
        CHECK(read_file(t.from / "a" / "Day" / "x.jpg") == "b");
    }
}

TEST_CASE("transfer: a sidecar does not end up beside another folder's photo") {
    for (const Names& names : {Names{"a/x.jpg", "b/x.jpg.xmp"}, Names{"b/x.jpg.xmp", "a/x.jpg"}}) {
        Tree t;
        for (const std::string& name : names) {
            fs::create_directories((t.from / name).parent_path());
            std::ofstream{t.from / name} << name;
        }
        const TransferResult result = t.run(TransferKind::move, names);
        CHECK(result.errors.empty());
        CHECK(listing(t.to).size() == 2);
        CHECK_FALSE((fs::exists(t.to / "x.jpg") && fs::exists(t.to / "x.jpg.xmp")));
        CHECK_FALSE((fs::exists(t.to / "x 2.jpg") && fs::exists(t.to / "x 2.jpg.xmp")));
    }
}

TEST_CASE("transfer: a duplicate's sidecar is not taken for one of another folder") {
    Tree t;
    fs::create_directories(t.from / "a");
    for (const char* const name : {"P1.jpg", "P1_01.jpg", "P1_01.jpg.xmp"}) {
        std::ofstream{t.from / "a" / name} << name;
    }
    CHECK(t.run(TransferKind::copy, {"a/P1.jpg", "a/P1_01.jpg"}).errors.empty());
    CHECK(listing(t.to) == Names{"P1.jpg", "P1_01.jpg", "P1_01.jpg.xmp"});
}

TEST_CASE("transfer: a refused item is not told as placed") {
    Tree t;
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                             .source = t.from,
                                                             .names = {"gone/x.jpg"},
                                                             .destination = t.from},
                                                            {}, {});
    CHECK(result.errors.size() == 1);
    CHECK(result.placed.empty());
}

TEST_CASE("transfer: nothing is taken through a link to a folder") {
    Tree t;
    fs::create_directory_symlink("Trip", t.from / "way");
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = {"way", "way/deep", "way/a.jpg", "notes.txt"},
                                   .destination = t.from / "Trip" / "deep"},
                                  {}, {});
    CHECK(result.errors.size() == 2);
    CHECK(listing(t.from / "Trip" / "deep") == Names{"b.jpg", "notes.txt", "way"});
}

TEST_CASE("transfer: items move off a disk mounted below the folder, not one mounted in them") {
    Tree t;
    const TempDir elsewhere;
    const fs::path disk = t.from / "usb";
    fs::create_directories(disk / "Day" / "inner");
    std::ofstream{disk / "x.jpg"} << "x";
    const auto run = [&](const Names& names, const fs::path& mounted) {
        return nordend::fs::run_transfer({.kind = TransferKind::move,
                                          .source = t.from,
                                          .names = names,
                                          .destination = t.to,
                                          .force_copy = true,
                                          .mount_table = table_of(elsewhere.path, mounted, "ext4")},
                                         {}, {});
    };
    CHECK(run({"usb/x.jpg"}, disk).refused.empty());
    CHECK(read_file(t.to / "x.jpg") == "x");
    CHECK_FALSE(run({"usb/Day"}, disk / "Day" / "inner").refused.empty());
    CHECK(fs::exists(disk / "Day" / "inner"));
}

TEST_CASE("transfer: onto FAT, names of several folders that differ in case are numbered") {
    Tree t;
    const TempDir elsewhere;
    for (const char* const name : {"a/X:.jpg", "b/x_.jpg", "c/x:.jpg"}) {
        fs::create_directories((t.from / name).parent_path());
        std::ofstream{t.from / name} << name;
    }
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = {"a/X:.jpg", "b/x_.jpg", "c/x:.jpg"},
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, t.to, "vfat")},
                                  {}, {});
    CHECK(result.errors.empty());
    CHECK(read_file(t.to / "x_.jpg") == "b/x_.jpg");
    std::set<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator{t.to}) {
        std::string name = entry.path().filename().string();
        std::ranges::replace(name, 'X', 'x');
        CHECK(names.insert(name).second);
    }
    CHECK(names.size() == 3);
}

TEST_CASE("transfer: onto FAT, letters beyond ASCII are one name in either case") {
    Tree t;
    const TempDir elsewhere;
    std::ofstream{t.from / "Ä:1"} << "changed";
    std::ofstream{t.from / "ä_1"} << "kept";
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = {"Ä:1", "ä_1"},
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, t.to, "exfat")},
                                  {}, {});
    CHECK(result.placed == Names{"Ä_1 2", "ä_1"});
}

TEST_CASE("transfer: onto FAT, of names that differ only in case the others get a number") {
    const Names names{"A.txt",        "a.txt",  "Ä",         "ä",
                      "P.jpg",        "p.jpg",  "P.jpg.xmp", "p.jpg.xmp",
                      "p_01.jpg.xmp", "q.jpg",  "Q.jpg.xmp", "q.jpg.xmp",
                      "a:.txt",       "A_.TXT", "alone"};
    const std::vector<std::pair<std::string, std::string>> expected{
        {"A.txt", "A.txt"},
        {"a 2.txt", "a.txt"},
        {"Ä", "Ä"},
        {"ä 2", "ä"},
        {"P.jpg", "P.jpg"},
        {"P.jpg.xmp", "P.jpg.xmp"},
        {"p 2.jpg", "p.jpg"},
        {"p 2.jpg.xmp", "p.jpg.xmp"},
        {"p 2_01.jpg.xmp", "p_01.jpg.xmp"},
        // Its own sidecar stays with a photo, not the one that sorts first.
        {"q.jpg", "q.jpg"},
        {"q.jpg.xmp", "q.jpg.xmp"},
        {"Q.jpg 2.xmp", "Q.jpg.xmp"},
        {"A_.TXT", "A_.TXT"},
        {"a_ 2.txt", "a:.txt"},
        {"alone", "alone"},
    };
    Tree t;
    const TempDir elsewhere;
    fs::create_directories(t.from / "In" / "Day");
    fs::create_directories(t.from / "In" / "day");
    std::ofstream{t.from / "In" / "Day" / "x"} << "Day";
    std::ofstream{t.from / "In" / "day" / "x"} << "day";
    for (const std::string& name : names) {
        std::ofstream{t.from / name} << name;
        std::ofstream{t.from / "In" / name} << name;
    }
    Names all = names;
    all.emplace_back("In");
    TransferRequest request{.kind = TransferKind::copy,
                            .source = t.from,
                            .names = all,
                            .destination = t.to,
                            .mount_table = table_of(elsewhere.path, t.to, "vfat")};
    const TransferResult result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.errors.empty());
    CHECK(result.renamed == 15);
    for (const fs::path& folder : {t.to, t.to / "In"}) {
        CAPTURE(folder);
        for (const auto& [name, content] : expected) {
            CAPTURE(name);
            CHECK(read_file(folder / name) == content);
        }
    }
    CHECK(read_file(t.to / "In" / "Day" / "x") == "Day");
    CHECK(read_file(t.to / "In" / "day 2" / "x") == "day");

    // Any other disk tells them apart.
    fs::create_directories(t.to / "other");
    request.destination = t.to / "other";
    request.mount_table = table_of(elsewhere.path, t.to / "other", "ext4");
    CHECK(nordend::fs::run_transfer(request, {}, {}).renamed == 0);
    CHECK(read_file(t.to / "other" / "a.txt") == "a.txt");
}

TEST_CASE("transfer: onto FAT, a photo changes along with a sidecar whose name is taken") {
    // p_01.jpg.xmp is a duplicate's of p.jpg, and one name with that of P_01.jpg.
    const Names names{"P_01.jpg", "P_01.jpg.xmp", "p.jpg", "p_01.jpg.xmp"};
    Tree t;
    const TempDir elsewhere;
    fs::create_directories(t.from / "In");
    for (const std::string& name : names) {
        std::ofstream{t.from / name} << name;
        std::ofstream{t.from / "In" / name} << name;
    }
    Names all = names;
    all.emplace_back("In");
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = all,
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, t.to, "vfat")},
                                  {}, {});
    CHECK(result.errors.empty());
    for (const fs::path& folder : {t.to, t.to / "In"}) {
        CAPTURE(folder);
        CHECK(read_file(folder / "P_01.jpg.xmp") == "P_01.jpg.xmp");
        CHECK(read_file(folder / "p 2.jpg") == "p.jpg");
        CHECK(read_file(folder / "p 2_01.jpg.xmp") == "p_01.jpg.xmp");
    }
}

TEST_CASE("transfer: onto FAT, a file left out does not take a name that differs only in case") {
    Tree t;
    const TempDir elsewhere;
    std::ofstream{t.from / "A.txt"} << "A";
    std::ofstream{t.from / "a.txt"} << "a";
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = t.from,
                                   .names = {"a.txt"},
                                   .destination = t.to,
                                   .force_copy = true,
                                   .mount_table = table_of(elsewhere.path, t.to, "vfat")},
                                  {}, {});
    CHECK(result.placed == Names{"a.txt"});
    CHECK(result.renamed == 0);
    CHECK(read_file(t.from / "A.txt") == "A");
}

TEST_CASE("transfer: onto FAT, a changed name gives no photo another's sidecar") {
    Tree t;
    const TempDir elsewhere;
    const Names names{"a_b.jpg", "a:b.jpg.xmp", "c:d.jpg", "c_d.jpg.xmp"};
    for (const std::string& name : names) {
        std::ofstream{t.from / name} << name;
    }
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = names,
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, t.to, "vfat")},
                                  {}, {});
    CHECK(result.placed == Names{"a_b.jpg", "a_b.jpg 2.xmp", "c_d 2.jpg", "c_d.jpg.xmp"});
}

TEST_CASE("transfer: onto FAT, a name does not depend on what is copied along with it") {
    Tree t;
    const TempDir elsewhere;
    for (const char* name : {"a:b.jpg", "a_b.jpg"}) {
        std::ofstream{t.from / name} << name;
    }
    fs::create_directories(t.from / "Day 1.5:");
    fs::create_directories(t.from / "Day 1.5_");
    TransferRequest request{.kind = TransferKind::copy,
                            .source = t.from,
                            .names = {"a:b.jpg", "a_b.jpg", "Day 1.5:"},
                            .destination = t.to,
                            .mount_table = table_of(elsewhere.path, t.to, "vfat")};
    TransferResult result = nordend::fs::run_transfer(request, {}, {});
    CHECK(result.placed == Names{"a_b 2.jpg", "a_b.jpg", "Day 1.5_ 2"});

    std::ofstream{t.from / "a:b.jpg"} << "newer";
    request.names = {"a:b.jpg"};
    Answer replace{.resolution = Resolution::replace};
    result = nordend::fs::run_transfer(request, {}, replace.callbacks());
    CHECK(result.placed == Names{"a_b 2.jpg"});
    CHECK(read_file(t.to / "a_b 2.jpg") == "newer");
    CHECK(read_file(t.to / "a_b.jpg") == "a_b.jpg");
}

TEST_CASE("transfer: onto FAT, Keep both leaves the names of later items alone") {
    Tree t;
    const TempDir elsewhere;
    for (const char* name : {"a:b", "a?b"}) {
        std::ofstream{t.from / name} << name;
    }
    std::ofstream{t.to / "a_b"} << "old";
    Answer both{.resolution = Resolution::keep_both};
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = t.from,
                                   .names = {"a:b", "a?b"},
                                   .destination = t.to,
                                   .force_copy = true,
                                   .mount_table = table_of(elsewhere.path, t.to, "vfat")},
                                  {}, both.callbacks());
    CHECK(both.asked == 1);
    CHECK(result.placed == Names{"a_b 3", "a_b 2"});
    CHECK(read_file(t.to / "a_b") == "old");
    CHECK(read_file(t.to / "a_b 3") == "a:b");
    CHECK(read_file(t.to / "a_b 2") == "a?b");
}

TEST_CASE("transfer: an undo gives items the names they had, sidecars too") {
    Tree t;
    for (const char* name : {"02_11.jpg", "02_11.jpg.xmp"}) {
        std::ofstream{t.from / name} << name;
    }
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = t.from,
                                   .names = {"02_11.jpg", "notes.txt"},
                                   .destination = t.to,
                                   .new_names = {{"02_11.jpg", "02:11.jpg"}}},
                                  {}, {});
    CHECK(result.placed == Names{"02:11.jpg", "notes.txt"});
    CHECK(result.renamed == 0);
    CHECK(read_file(t.to / "02:11.jpg.xmp") == "02_11.jpg.xmp");
}

TEST_CASE("transfer: a move onto FAT is undone with the names inside folders, and redone") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = table_of(elsewhere.path, t.to, "vfat");
    fs::create_directories(t.from / "Day:" / "1?" / "2.");
    for (const char* const name : {"a:b", "a_b", "1?/c.", "1?/2./A", "1?/2./a", "1?/2./x"}) {
        std::ofstream{t.from / "Day:" / name} << name;
    }
    fs::create_symlink("x", t.from / "Day:" / "l|k");
    const auto tree = [](const fs::path& top) {
        std::map<std::string, std::string> found;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator{top}) {
            found.emplace(entry.path().lexically_relative(top).string(),
                          entry.is_regular_file() ? read_file(entry.path()) : "");
        }
        return found;
    };
    const auto before = tree(t.from);
    const timespec date = stat_of(t.from / "Day:" / "1?").st_mtim;

    for (const bool copies : {true, false}) {  // the way back
        CAPTURE(copies);
        const TransferResult moved = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                .source = t.from,
                                                                .names = {"Day:"},
                                                                .destination = t.to,
                                                                .force_copy = true,
                                                                .mount_table = table},
                                                               {}, {});
        REQUIRE(moved.errors.empty());
        CHECK(moved.renamed == 7);
        CHECK(moved.changed_names.size() == 6);  // "Day:" itself is an item
        CHECK(fs::exists(t.to / "Day_" / "1_" / "2_" / "a 2"));
        CHECK(fs::exists(t.to / "Day_" / "a_b 2"));
        std::vector<TransferRequest> back =
            nordend::views::move_back({.kind = nordend::views::FileOperation::Kind::move,
                                       .items = moved.items,
                                       .modes = {},
                                       .changed_names = moved.changed_names});
        REQUIRE(back.size() == 1);
        back.front().force_copy = copies;
        const TransferResult undone = nordend::fs::run_transfer(back.front(), {}, {});
        CHECK(undone.errors.empty());
        CHECK(undone.not_given_back == 0);
        CHECK(undone.changed_names.empty());
        CHECK(tree(t.from) == before);
        CHECK(stat_of(t.from / "Day:" / "1?").st_mtim.tv_nsec == date.tv_nsec);
        CHECK(listing(t.to).empty());
    }
}

TEST_CASE("transfer: a name that cannot be given back leaves the file as it is") {
    Tree t;
    fs::create_directories(t.from / "Day" / "in_");
    for (const char* const name : {"Day/a_b", "Day/a:b", "Day/c_", "Day/in_/d_"}) {
        std::ofstream{t.from / name} << name;
    }
    const TransferResult result = t.run(TransferKind::move, {"Day"}, {}, false);
    REQUIRE(result.errors.empty());
    const TransferRequest back{
        .kind = TransferKind::move,
        .source = t.to,
        .names = {"Day"},
        .destination = t.from,
        .give_back = {{.path = (t.to / "Day/a_b").string(), .name = "a:b"},
                      {.path = (t.to / "Day/gone_").string(), .name = "gone:"},
                      {.path = (t.to / "Day/c_").string(), .name = "c:"},
                      {.path = (t.to / "Day/in_").string(), .name = "in:"},
                      {.path = (t.to / "Day/in_/d_").string(), .name = "d:"},
                      {.path = (t.to / "other/e_").string(), .name = "e:"}}};
    const TransferResult undone = nordend::fs::run_transfer(back, {}, {});
    CHECK(undone.errors.empty());
    CHECK(undone.not_given_back == 1);  // files that are gone do not count
    CHECK(listing(t.from / "Day") == Names{"a:b", "a_b", "c:", "in:"});
    CHECK(read_file(t.from / "Day" / "a:b") == "Day/a:b");
    CHECK(read_file(t.from / "Day" / "a_b") == "Day/a_b");
    CHECK(listing(t.from / "Day" / "in:") == Names{"d:"});
}

TEST_CASE("transfer: names given back into a merged folder are those of the moved files") {
    Tree t;
    fs::create_directories(t.to / "Day");
    fs::create_directories(t.from / "Day");
    for (const char* const name : {"a_", "b_"}) {
        std::ofstream{t.to / "Day" / name} << "moved";
    }
    std::ofstream{t.from / "Day" / "a_"} << "mine";
    const TransferCallbacks callbacks{.progress = {}, .resolve = [](const Conflict& conflict) {
                                          return conflict.directory ? Resolution::replace
                                                                    : Resolution::skip;
                                      }};
    const TransferResult undone = nordend::fs::run_transfer(
        {.kind = TransferKind::move,
         .source = t.to,
         .names = {"Day"},
         .destination = t.from,
         .give_back = {{.path = (t.to / "Day/a_").string(), .name = "a:"},
                       {.path = (t.to / "Day/b_").string(), .name = "b:"}}},
        {}, callbacks);
    CHECK(undone.not_given_back == 1);
    CHECK(read_file(t.from / "Day" / "a_") == "mine");
    CHECK(read_file(t.from / "Day" / "b:") == "moved");
    CHECK(undone.items ==
          std::vector{PlacedItem{.from = t.to / "Day" / "b_", .to = t.from / "Day" / "b:"}});
}

namespace {

// Day/ with a photo and two sidecars moved from FAT, and the names they had.
TransferRequest photo_back(Tree& t, const Names& recorded) {
    fs::create_directories(t.to / "Day");
    for (const char* const name : {"1_2.jpg", "1_2.jpg.xmp", "1_2_01.jpg.xmp"}) {
        std::ofstream{t.to / "Day" / name} << name;
    }
    TransferRequest back{
        .kind = TransferKind::move, .source = t.to, .names = {"Day"}, .destination = t.from};
    for (const std::string& name : recorded) {
        std::string old = name;
        old.at(1) = ':';
        back.give_back.push_back({.path = (t.to / "Day" / name).string(), .name = old});
    }
    return back;
}

const Names kPhoto{"1_2.jpg", "1_2.jpg.xmp", "1_2_01.jpg.xmp"};
const Names kPhotoBefore{"1:2.jpg", "1:2.jpg.xmp", "1:2_01.jpg.xmp"};

}  // namespace

TEST_CASE("transfer: a photo and its sidecars get their names back together") {
    for (const bool merged : {false, true}) {
        for (const bool copies : {false, true}) {
            CAPTURE(merged);
            CAPTURE(copies);
            Answer merge{.resolution = Resolution::replace};
            const auto run = [&](Tree& t, const Names& recorded) {
                TransferRequest back = photo_back(t, recorded);
                back.force_copy = copies;
                if (merged) {
                    fs::create_directories(t.from / "Day");
                }
                return nordend::fs::run_transfer(back, {}, merge.callbacks());
            };
            {
                Tree t;
                const TransferResult result = run(t, kPhoto);
                CHECK(result.not_given_back == 0);
                CHECK(listing(t.from / "Day") == kPhotoBefore);
            }
            {
                // A sidecar with no record, made on the disk since.
                Tree t;
                const TransferResult result = run(t, {"1_2.jpg", "1_2.jpg.xmp"});
                CHECK(result.not_given_back == 0);
                CHECK(listing(t.from / "Day") == kPhotoBefore);
            }
            {
                // The photo's record is missing: its sidecars stay with it.
                Tree t;
                const TransferResult result = run(t, {"1_2.jpg.xmp"});
                CHECK(result.not_given_back == 1);
                CHECK(listing(t.from / "Day") == kPhoto);
            }
            for (const std::string& taken : kPhotoBefore) {
                CAPTURE(taken);
                Tree t;
                fs::create_directories((merged ? t.from : t.to) / "Day");
                std::ofstream{(merged ? t.from : t.to) / "Day" / taken} << "mine";
                const TransferResult result = run(t, kPhoto);
                CHECK(result.not_given_back == 3);
                Names expected = kPhoto;
                expected.push_back(taken);
                std::ranges::sort(expected);
                CHECK(listing(t.from / "Day") == expected);
                CHECK(read_file(t.from / "Day" / taken) == "mine");
            }
        }
    }
}

TEST_CASE("transfer: a sidecar that was in a merged folder before keeps its name") {
    Tree t;
    fs::create_directories(t.from / "Day");
    TransferRequest back = photo_back(t, {"1_2.jpg", "1_2.jpg.xmp"});
    fs::rename(t.to / "Day" / "1_2_01.jpg.xmp", t.from / "Day" / "1_2_01.jpg.xmp");
    Answer merge{.resolution = Resolution::replace};
    const TransferResult result = nordend::fs::run_transfer(back, {}, merge.callbacks());
    CHECK(result.not_given_back == 0);
    CHECK(listing(t.from / "Day") == Names{"1:2.jpg", "1:2.jpg.xmp", "1_2_01.jpg.xmp"});
}

TEST_CASE("transfer: names come back in a folder that arrived in part") {
    if (geteuid() == 0) {
        return;  // root ignores permissions
    }
    for (const bool merged : {false, true}) {
        CAPTURE(merged);
        // The one that cannot be read: another file, the photo, a sidecar.
        for (const std::string locked : {"x_y", "1_2.jpg", "1_2.jpg.xmp"}) {
            CAPTURE(locked);
            Tree t;
            TransferRequest back = photo_back(t, {"1_2.jpg", "1_2.jpg.xmp", "1_2_01.jpg.xmp"});
            std::ofstream{t.to / "Day" / "x_y"} << "x";
            back.give_back.push_back({.path = (t.to / "Day" / "x_y").string(), .name = "x:y"});
            back.force_copy = true;
            fs::path from = t.from / "Day";
            if (merged) {
                // Day/ in In/, which is merged.
                fs::create_directories(t.to / "In");
                fs::rename(t.to / "Day", t.to / "In" / "Day");
                fs::create_directories(t.from / "In");
                for (nordend::fs::ChangedName& name : back.give_back) {
                    name.path = (t.to / "In" / "Day" / fs::path{name.path}.filename()).string();
                }
                back.names = {"In"};
                from = t.from / "In" / "Day";
            }
            const fs::path stays = (merged ? t.to / "In" : t.to) / "Day" / locked;
            fs::permissions(stays, fs::perms::none);
            Answer merge{.resolution = Resolution::replace};
            const TransferResult result = nordend::fs::run_transfer(back, {}, merge.callbacks());
            CHECK(result.errors.size() == 1);
            CHECK(result.items.empty());  // nothing for a redo
            CHECK(fs::exists(stays));
            if (locked == "x_y") {
                CHECK(result.not_given_back == 1);
                CHECK(listing(from) == kPhotoBefore);
            } else {
                CHECK(result.not_given_back == 3);
                Names expected = kPhoto;
                std::erase(expected, locked);
                expected.emplace_back("x:y");
                CHECK(listing(from) == expected);
            }
        }
    }
}

TEST_CASE("transfer: an undo repeated for a file that did not come back") {
    if (geteuid() == 0) {
        return;  // root ignores permissions
    }
    Answer merge{.resolution = Resolution::replace};
    const auto twice = [&](Tree& t, TransferRequest& back, const std::string& locked) {
        std::ofstream{t.to / "Day" / "x_y"} << "x";
        fs::create_directories(t.to / "Day" / "in");
        std::ofstream{t.to / "Day" / "in" / "d_"} << "d";
        back.give_back.push_back({.path = (t.to / "Day" / "x_y").string(), .name = "x:y"});
        back.give_back.push_back({.path = (t.to / "Day" / "in" / "d_").string(), .name = "d:"});
        back.force_copy = true;
        const fs::path stays = t.to / "Day" / locked;
        fs::permissions(stays, fs::perms::none);
        const TransferResult first = nordend::fs::run_transfer(back, {}, merge.callbacks());
        CHECK(first.errors.size() == 1);
        CHECK(listing(t.from / "Day" / "in") == Names{"d:"});
        fs::permissions(stays, fs::perms::owner_read | fs::perms::owner_write);
        return nordend::fs::run_transfer(back, {}, merge.callbacks());
    };
    SUBCASE("the names given back the first time do not count as changed") {
        Tree t;
        TransferRequest back = photo_back(t, kPhoto);
        const TransferResult second = twice(t, back, "x_y");
        CHECK(second.errors.empty());
        CHECK(second.not_given_back == 0);
        Names expected = kPhotoBefore;
        expected.insert(expected.end(), {"in", "x:y"});
        CHECK(listing(t.from / "Day") == expected);
    }
    // A sidecar with no record too: made on the other disk since.
    for (const Names& recorded : {kPhoto, Names{"1_2.jpg"}}) {
        for (const std::string& locked : kPhoto) {
            if (recorded.size() == 1 && locked == "1_2.jpg") {
                continue;  // its sidecars, there first, look like someone else's
            }
            CAPTURE(recorded.size());
            CAPTURE(locked);
            Tree t;
            TransferRequest back = photo_back(t, recorded);
            const TransferResult second = twice(t, back, locked);
            CHECK(second.errors.empty());
            Names expected = kPhoto;
            expected.insert(expected.end(), {"in", "x:y"});
            CHECK(listing(t.from / "Day") == expected);
        }
    }
}

TEST_CASE("transfer: onto FAT, a copy records no names, and a move only so many") {
    Tree t;
    const TempDir elsewhere;
    fs::create_directories(t.from / "Day");
    for (const char* const name : {"a:", "b:", "c:"}) {
        std::ofstream{t.from / "Day" / name} << name;
    }
    TransferRequest request{.kind = TransferKind::copy,
                            .source = t.from,
                            .names = {"Day"},
                            .destination = t.to,
                            .force_copy = true,
                            .mount_table = table_of(elsewhere.path, t.to, "vfat"),
                            .most_changed_names = 2};
    const TransferResult copied = nordend::fs::run_transfer(request, {}, {});
    CHECK(copied.renamed == 3);
    CHECK(copied.changed_names.empty());
    CHECK(copied.changed_names_lost == 0);
    fs::remove_all(t.to / "Day");
    request.kind = TransferKind::move;
    const TransferResult moved = nordend::fs::run_transfer(request, {}, {});
    CHECK(moved.changed_names.size() == 2);
    CHECK(moved.changed_names_lost == 1);
}

TEST_CASE("transfer: onto FAT, a changed name that is there is asked about, folders merge") {
    Tree t;
    const TempDir elsewhere;
    fs::create_directories(t.from / "02:11");
    std::ofstream{t.from / "02:11" / "a:b"} << "new";
    std::ofstream{t.from / "02:11" / "c"} << "c";
    fs::create_directories(t.to / "02_11");
    std::ofstream{t.to / "02_11" / "a_b"} << "old";
    Names asked;
    const TransferCallbacks callbacks{
        .progress = {}, .resolve = [&asked](const Conflict& conflict) {
            asked.push_back(conflict.name);
            return conflict.directory ? Resolution::replace : Resolution::skip;
        }};
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = {"02:11"},
                                   .destination = t.to,
                                   .mount_table = table_of(elsewhere.path, t.to, "ntfs3")},
                                  {}, callbacks);
    CHECK(result.errors.empty());
    CHECK(result.renamed == 0);
    CHECK(asked == Names{"02_11", "a_b"});
    CHECK(read_file(t.to / "02_11" / "a_b") == "old");
    CHECK(read_file(t.to / "02_11" / "c") == "c");
}

TEST_CASE("transfer: a loose file written to while it moves to another disk stays") {
    const auto check = [](bool on_share, bool replace) {
        CAPTURE(on_share);
        CAPTURE(replace);
        Tree t;
        const fs::path source = t.from / "big.raw";
        const std::string data(3U << 20U, 'x');
        std::ofstream{source, std::ios::binary} << data;
        if (replace) {
            std::ofstream{t.to / "big.raw"} << "old";
        }
        const TempDir elsewhere;
        const fs::path table =
            on_share ? table_of(elsewhere.path, t.from, "nfs4") : fs::path{"/proc/self/mountinfo"};
        bool written = false;
        const TransferResult result =
            t.run(TransferKind::move, {"big.raw"},
                  {.progress =
                       [&](const TransferProgress& progress) {
                           if (progress.bytes_done > 0 && !written) {
                               written = true;
                               std::ofstream{source, std::ios::app} << "newer";
                           }
                       },
                   .resolve = [](const Conflict& /*conflict*/) { return Resolution::replace; }},
                  true, {}, table);
        CHECK(result.errors.size() == 1);
        CHECK(result.items.empty());
        if (replace) {
            CHECK(read_file(t.to / "big.raw") == "old");
            CHECK(listing(t.to) == Names{"big.raw"});
        } else {
            CHECK(listing(t.to).empty());
        }
        REQUIRE(written);
        const bool kept = read_file(source) == data + "newer";
        CHECK(kept);
    };
    SUBCASE("a free name") {
        for (const bool on_share : {false, true}) {
            check(on_share, false);
        }
    }
    SUBCASE("in place of another") {
        for (const bool on_share : {false, true}) {
            check(on_share, true);
        }
    }
}

TEST_CASE("transfer: a loose file replaced with the same size while moving stays") {
    Tree t;
    const fs::path source = t.from / "notes.txt";
    const std::string before = read_file(source);
    const std::string after(before.size(), '!');
    fs::path table{"/proc/self/mountinfo"};
    const TempDir elsewhere;
    SUBCASE("local") {}
    SUBCASE("on a share") { table = table_of(elsewhere.path, t.from, "nfs4"); }
    bool replaced = false;
    const TransferResult result = t.run(TransferKind::move, {"notes.txt"},
                                        {.progress =
                                             [&](const TransferProgress& progress) {
                                                 if (progress.bytes_done > 0 && !replaced) {
                                                     replaced = true;
                                                     const fs::path temp = t.from / ".replacement";
                                                     std::ofstream{temp} << after;
                                                     fs::rename(temp, source);
                                                 }
                                             },
                                         .resolve = nullptr},
                                        true, {}, table);
    REQUIRE(replaced);
    CHECK(result.errors == Names{"notes.txt: changed while being copied"});
    CHECK(result.items.empty());
    CHECK(listing(t.to).empty());
    CHECK(read_file(source) == after);
}

TEST_CASE("transfer: a file does not replace itself under its other name") {
    Tree t;
    std::ofstream{t.from / "one.txt"} << "one";
    fs::create_hard_link(t.from / "one.txt", t.to / "one.txt");
    for (const bool between_disks : {false, true}) {
        const TransferResult result =
            t.run(TransferKind::move, {"one.txt"},
                  {.progress = nullptr,
                   .resolve = [](const Conflict& /*conflict*/) { return Resolution::replace; }},
                  between_disks);
        CHECK(result.errors.size() == 1);
        CHECK(result.items.empty());
        CHECK(read_file(t.from / "one.txt") == "one");
        CHECK(read_file(t.to / "one.txt") == "one");
    }
}

TEST_CASE("transfer: a loose file deleted while it moves to another disk still arrives") {
    Tree t;
    const std::string data(3U << 20U, 'x');
    std::ofstream{t.from / "big.raw", std::ios::binary} << data;
    fs::path table{"/proc/self/mountinfo"};
    const TempDir elsewhere;
    SUBCASE("local") {}
    SUBCASE("on a share") { table = table_of(elsewhere.path, t.from, "nfs4"); }
    const TransferResult result = t.run(TransferKind::move, {"big.raw"},
                                        {.progress =
                                             [&](const TransferProgress& progress) {
                                                 if (progress.bytes_done > 0) {
                                                     fs::remove(t.from / "big.raw");
                                                 }
                                             },
                                         .resolve = nullptr},
                                        true, {}, table);
    CHECK(result.errors.empty());
    CHECK(result.items.size() == 1);
    const bool arrived = read_file(t.to / "big.raw") == data;
    CHECK(arrived);
}

TEST_CASE("transfer: items found in / move to another disk") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = elsewhere.path / "mountinfo";
    std::ofstream{table} << "1 0 0:1 / / rw - ext4 /dev/a rw\n"
                         << "2 1 0:2 / /proc rw - proc proc rw\n";
    const fs::path item = fs::canonical(t.from / "Trip" / "a.jpg");
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                             .source = "/",
                                                             .names = {item.relative_path()},
                                                             .destination = t.to,
                                                             .force_copy = true,
                                                             .mount_table = table},
                                                            {}, {});
    CHECK(result.errors.empty());
    CHECK(fs::exists(t.to / "a.jpg"));
    CHECK_FALSE(fs::exists(item));
}

TEST_CASE("by_disk: one request for the folders of a disk, a linked folder its own") {
    const TempDir dir;
    const fs::path root = dir.path / "root";
    fs::create_directories(root / "a" / "in");
    fs::create_directories(root / "b");
    fs::create_directories(dir.path / "real");
    fs::create_directory_symlink(dir.path / "real", root / "link");
    using nordend::fs::by_disk;
    using nordend::fs::SourceItems;
    const auto shown = [](const std::vector<SourceItems>& requests) {
        std::vector<std::pair<fs::path, std::vector<std::string>>> out;
        for (const SourceItems& items : requests) {
            out.emplace_back(items.folder, items.names);
        }
        return out;
    };
    using Shown = std::vector<std::pair<fs::path, std::vector<std::string>>>;
    CHECK(shown(by_disk({root / "a" / "x", root / "a" / "in" / "x", root / "a" / "y"})) ==
          Shown{{root / "a", {"x", "y", "in/x"}}});
    CHECK(shown(by_disk({root / "a" / "x", root / "b" / "x"})) == Shown{{root, {"a/x", "b/x"}}});
    CHECK(shown(by_disk({root / "a" / "x", root / "link" / "x", root / "b" / "x"})) ==
          Shown{{root, {"a/x", "b/x"}}, {root / "link", {"x"}}});
    // What cannot be looked at goes on its own, and its transfer says why.
    CHECK(shown(by_disk({root / "a" / "x", root / "gone" / "x"})) ==
          Shown{{root / "a", {"x"}}, {root / "gone", {"x"}}});
    CHECK(by_disk({}).empty());
}

namespace {

bool process_holds_inode(dev_t device, ino_t inode) {
    std::error_code ignored;
    for (const fs::directory_entry& entry : fs::directory_iterator{"/proc/self/fd", ignored}) {
        int fd = -1;
        try {
            fd = std::stoi(entry.path().filename().string());
        } catch (...) {
            continue;
        }
        struct stat info{};
        if (fd >= 0 && ::fstat(fd, &info) == 0 && info.st_dev == device && info.st_ino == inode) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("transfer: replacing a copy flushes before rename, plain copy still paces") {
    Tree t;
    std::ofstream{t.from / "a.txt"} << "new a";
    std::ofstream{t.from / "b.txt"} << "new b";
    std::ofstream{t.to / "a.txt"} << "old a";
    std::ofstream{t.to / "b.txt"} << "old b";

    bool checked_replace = false;
    bool held_after_replace = true;
    const TransferResult replaced = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = t.from,
         .names = {"a.txt", "b.txt"},
         .destination = t.to,
         .threads = 1},
        {},
        {.progress =
             [&](const TransferProgress& progress) {
                 if (!checked_replace && progress.files_done == 1) {
                     checked_replace = true;
                     const struct stat placed = stat_of(t.to / "a.txt");
                     held_after_replace = process_holds_inode(placed.st_dev, placed.st_ino);
                 }
             },
         .resolve = [](const Conflict& /*conflict*/) { return Resolution::replace; }});
    CHECK(replaced.errors.empty());
    CHECK(replaced.replaced == 2);
    CHECK(checked_replace);
    CHECK_FALSE(held_after_replace);
    CHECK(read_file(t.to / "a.txt") == "new a");
    CHECK(read_file(t.to / "b.txt") == "new b");

    // Merging a folder with Replace also flushes each replaced file before rename.
    fs::create_directories(t.to / "Trip");
    std::ofstream{t.to / "Trip" / "a.jpg"} << "old trip a";
    bool checked_merge = false;
    bool held_after_merge = true;
    const TransferResult merged = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = t.from,
         .names = {"Trip"},
         .destination = t.to,
         .threads = 1},
        {},
        {.progress =
             [&](const TransferProgress& progress) {
                 if (!checked_merge && progress.files_done == 1 &&
                     read_file(t.to / "Trip" / "a.jpg") == "Trip/a.jpg") {
                     checked_merge = true;
                     const struct stat placed = stat_of(t.to / "Trip" / "a.jpg");
                     held_after_merge = process_holds_inode(placed.st_dev, placed.st_ino);
                 }
             },
         .resolve = [](const Conflict& /*conflict*/) { return Resolution::replace; }});
    CHECK(merged.errors.empty());
    CHECK(checked_merge);
    CHECK_FALSE(held_after_merge);
    CHECK(read_file(t.to / "Trip" / "a.jpg") == "Trip/a.jpg");

    // Plain copy without Replace still uses the paced path (keeps fd open until finish()).
    Tree plain;
    std::ofstream{plain.from / "p1.txt"} << "p1";
    std::ofstream{plain.from / "p2.txt"} << "p2";
    bool checked_plain = false;
    bool held_after_plain = false;
    const TransferResult copied = nordend::fs::run_transfer(
        {.kind = TransferKind::copy,
         .source = plain.from,
         .names = {"p1.txt", "p2.txt"},
         .destination = plain.to,
         .threads = 1},
        {},
        {.progress =
             [&](const TransferProgress& progress) {
                 if (!checked_plain && progress.files_done == 1) {
                     checked_plain = true;
                     const struct stat placed = stat_of(plain.to / "p1.txt");
                     held_after_plain = process_holds_inode(placed.st_dev, placed.st_ino);
                 }
             },
         .resolve = nullptr});
    CHECK(copied.errors.empty());
    CHECK(checked_plain);
    CHECK(held_after_plain);
}

TEST_CASE("transfer: destination folder stays open during transfer and closes after") {
    const auto open_descriptors = [] {
        return std::ranges::distance(fs::directory_iterator{"/proc/self/fd"});
    };
    Tree t;
    const struct stat to_info = stat_of(t.to);
    bool pinned = false;
    const auto before = open_descriptors();
    const TransferResult result = nordend::fs::run_transfer(
        {.kind = TransferKind::move, .source = t.from, .names = {"notes.txt"}, .destination = t.to},
        {},
        {.progress =
             [&](const TransferProgress& /*progress*/) {
                 if (process_holds_inode(to_info.st_dev, to_info.st_ino)) {
                     pinned = true;
                 }
             },
         .resolve = nullptr});
    CHECK(result.errors.empty());
    CHECK(pinned);
    CHECK(open_descriptors() == before);
}

TEST_CASE("transfer: orphan sidecar conflict names it, counts replaced and refuses a folder") {
    Tree t;
    std::ofstream{t.to / "P1.ORF.xmp"} << "orphan";
    std::vector<Conflict> asked;
    const TransferResult replaced =
        t.run(TransferKind::copy, {"P1.ORF"},
              {.progress = nullptr, .resolve = [&](const Conflict& conflict) {
                   asked.push_back(conflict);
                   return Resolution::replace;
               }});
    CHECK(replaced.errors.empty());
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF.xmp");
    CHECK_FALSE(asked[0].target_directory);
    CHECK(replaced.replaced == 1);
    CHECK(replaced.items.empty());
    CHECK(read_file(t.to / "P1.ORF") == "P1.ORF");
    CHECK(read_file(t.to / "P1.ORF.xmp") == "P1.ORF.xmp");

    // A folder taking a sidecar's name: reported as a target directory and never replaced.
    Tree u;
    fs::create_directories(u.to / "P1.ORF.xmp");
    std::ofstream{u.to / "P1.ORF.xmp" / "keep.txt"} << "keep";
    asked.clear();
    const TransferResult blocked =
        u.run(TransferKind::copy, {"P1.ORF"},
              {.progress = nullptr, .resolve = [&](const Conflict& conflict) {
                   asked.push_back(conflict);
                   return Resolution::replace;
               }});
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF.xmp");
    CHECK(asked[0].target_directory);
    CHECK_FALSE(blocked.errors.empty());
    CHECK_FALSE(fs::exists(u.to / "P1.ORF"));
    CHECK(read_file(u.to / "P1.ORF.xmp" / "keep.txt") == "keep");

    // Same when the photo itself also exists as a file alongside the conflicting sidecar folder.
    std::ofstream{u.to / "P1.ORF"} << "existing photo";
    asked.clear();
    const TransferResult blocked_both =
        u.run(TransferKind::copy, {"P1.ORF"},
              {.progress = nullptr, .resolve = [&](const Conflict& conflict) {
                   asked.push_back(conflict);
                   return Resolution::replace;
               }});
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].name == "P1.ORF.xmp");
    CHECK(asked[0].target_directory);
    CHECK_FALSE(blocked_both.errors.empty());
    CHECK(read_file(u.to / "P1.ORF") == "existing photo");
    CHECK(read_file(u.to / "P1.ORF.xmp" / "keep.txt") == "keep");
}

TEST_CASE("transfer: failed copy of read-only folders cleans up its temporary directory") {
    if (geteuid() == 0) {
        return;  // root ignores 0555 on remove_all
    }
    Tree t;
    const fs::path ro = t.from / "ro";
    const fs::path inner = ro / "inner";
    fs::create_directories(inner);
    std::ofstream{inner / "a.txt"} << "secret";
    fs::permissions(inner, fs::perms::owner_read | fs::perms::owner_exec);
    fs::permissions(ro, fs::perms::owner_read | fs::perms::owner_exec);

    struct Restore {
        fs::path a;
        fs::path b;

        ~Restore() {
            std::error_code ignored;
            fs::permissions(a, fs::perms::owner_all, ignored);
            fs::permissions(b, fs::perms::owner_all, ignored);
        }
    } const restore{ro, inner};

    // Race target into place after the file is copied so finish() applies 0555 and rename_new()
    // fails with EEXIST, invoking give_up().
    bool raced = false;
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = t.from,
                                   .names = {"ro"},
                                   .destination = t.to,
                                   .threads = 1},
                                  {},
                                  {.progress =
                                       [&](const TransferProgress& progress) {
                                           if (!raced && progress.files_done == 1) {
                                               raced = true;
                                               fs::create_directory(t.to / "ro");
                                           }
                                       },
                                   .resolve = nullptr});
    CHECK(raced);
    CHECK_FALSE(result.errors.empty());
    CHECK(listing(t.to) == Names{"ro"});
}

TEST_CASE("transfer: fuseblk is synced whole, non-block FUSE mounts are not") {
    CHECK(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuseblk"));
    CHECK_FALSE(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuse"));
    CHECK_FALSE(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuse.sshfs"));
    CHECK_FALSE(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuse.gvfsd-fuse"));
    CHECK_FALSE(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuse.rclone"));
    CHECK_FALSE(nordend::fs::synced_whole_type(FUSE_SUPER_MAGIC, "fuse.mtpfs"));
    CHECK(nordend::fs::synced_whole_type(MSDOS_SUPER_MAGIC, "vfat"));
    CHECK(nordend::fs::synced_whole_type(EXFAT_SUPER_MAGIC, "exfat"));
    CHECK(nordend::fs::synced_whole_type(0x5346544eULL, "ntfs"));
    CHECK(nordend::fs::synced_whole_type(0x7366746eULL, "ntfs3"));
    CHECK_FALSE(nordend::fs::synced_whole_type(EXT4_SUPER_MAGIC, "ext4"));
}

TEST_CASE("transfer: new folder files on gvfs go through a temporary name and check size") {
    const auto make_source = [](const fs::path& root) {
        fs::create_directories(root / "Trip" / "deep");
        const std::string big(5000, 'x');
        std::ofstream{root / "one.jpg"} << big;
        std::ofstream{root / "Trip" / "big.jpg"} << big;
        std::ofstream{root / "Trip" / "deep" / "big2.jpg"} << big;
        std::ofstream{root / "Trip" / "small.txt"} << "small";
    };
    const auto find_part = [](const fs::path& top, bool inside_folder) -> fs::path {
        std::error_code ignored;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator{top, ignored}) {
            if (!entry.is_regular_file(ignored)) {
                continue;
            }
            const bool nested = entry.path().parent_path() != top;
            if (nested != inside_folder) {
                continue;
            }
            if (entry.path().filename().string().starts_with(".nordend-part-") &&
                entry.file_size(ignored) == 5000) {
                return entry.path();
            }
        }
        return {};
    };

    // Server refuses large files at close/rename: temporary file disappears before publish().
    {
        const TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(to);
        make_source(from);
        const TempDir elsewhere;
        const fs::path table = table_of(elsewhere.path, to, "fuse.gvfsd-fuse");

        int saw_temp = 0;
        const TransferResult result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"Trip"},
             .destination = to,
             .mount_table = table,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     if (const fs::path part = find_part(to, true); !part.empty()) {
                         ++saw_temp;
                         std::error_code ignored;
                         fs::remove(part, ignored);
                     }
                 },
             .resolve = nullptr});
        CHECK(saw_temp == 2);
        CHECK(result.placed.empty());
        CHECK(result.files_done == 1);
        REQUIRE(result.errors.size() == 2);
        CHECK(std::ranges::any_of(
            result.errors, [](const std::string& e) { return e.starts_with("Trip/big.jpg:"); }));
        CHECK(std::ranges::any_of(result.errors, [](const std::string& e) {
            return e.starts_with("Trip/deep/big2.jpg:");
        }));
        CHECK(read_file(to / "Trip" / "small.txt") == "small");
        CHECK_FALSE(fs::exists(to / "Trip" / "big.jpg"));
        CHECK_FALSE(fs::exists(to / "Trip" / "deep" / "big2.jpg"));
    }

    // Server truncates files silently: size after rename does not match what was written.
    {
        const TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(to);
        make_source(from);
        const TempDir elsewhere;
        const fs::path table = table_of(elsewhere.path, to, "fuse.gvfsd-fuse");

        const TransferResult folder_result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"Trip"},
             .destination = to,
             .mount_table = table,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     if (const fs::path part = find_part(to, true); !part.empty()) {
                         [[maybe_unused]] const int cut = ::truncate(part.c_str(), 100);
                     }
                 },
             .resolve = nullptr});
        CHECK(folder_result.placed.empty());
        CHECK(folder_result.files_done == 1);
        REQUIRE(folder_result.errors.size() == 2);
        CHECK(std::ranges::any_of(folder_result.errors, [](const std::string& e) {
            return e.starts_with("Trip/big.jpg:");
        }));
        CHECK(std::ranges::any_of(folder_result.errors, [](const std::string& e) {
            return e.starts_with("Trip/deep/big2.jpg:");
        }));
        CHECK(read_file(to / "Trip" / "small.txt") == "small");
        CHECK_FALSE(fs::exists(to / "Trip" / "big.jpg"));
        CHECK_FALSE(fs::exists(to / "Trip" / "deep" / "big2.jpg"));

        // Single loose file on gvfs, truncated after write.
        const TransferResult file_result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"one.jpg"},
             .destination = to,
             .mount_table = table,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     if (const fs::path part = find_part(to, false); !part.empty()) {
                         [[maybe_unused]] const int cut = ::truncate(part.c_str(), 100);
                     }
                 },
             .resolve = nullptr});
        CHECK(file_result.placed.empty());
        CHECK(file_result.files_done == 0);
        REQUIRE(file_result.errors.size() == 1);
        CHECK(file_result.errors[0].starts_with("one.jpg:"));
        CHECK_FALSE(fs::exists(to / "one.jpg"));
    }

    // Server reports size 0 after rename (e.g. WebDAV without getcontentlength): report an error
    // naming the file, do not count it as done, and keep the written file on disk.
    {
        const TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(to);
        make_source(from);
        const TempDir elsewhere;
        const fs::path table = table_of(elsewhere.path, to, "fuse.gvfsd-fuse");

        const TransferResult folder_result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"Trip"},
             .destination = to,
             .mount_table = table,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     if (const fs::path part = find_part(to, true); !part.empty()) {
                         [[maybe_unused]] const int cut = ::truncate(part.c_str(), 0);
                     }
                 },
             .resolve = nullptr});
        CHECK(folder_result.placed.empty());
        CHECK(folder_result.files_done == 1);
        REQUIRE(folder_result.errors.size() == 2);
        CHECK(std::ranges::any_of(folder_result.errors, [](const std::string& e) {
            return e == "Trip/big.jpg: size reported as 0; could not verify the written file";
        }));
        CHECK(std::ranges::any_of(folder_result.errors, [](const std::string& e) {
            return e == "Trip/deep/big2.jpg: size reported as 0; could not verify the written file";
        }));
        CHECK(fs::exists(to / "Trip" / "big.jpg"));
        CHECK(fs::exists(to / "Trip" / "deep" / "big2.jpg"));
        CHECK(read_file(to / "Trip" / "small.txt") == "small");

        const TransferResult file_result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"one.jpg"},
             .destination = to,
             .mount_table = table,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     if (const fs::path part = find_part(to, false); !part.empty()) {
                         [[maybe_unused]] const int cut = ::truncate(part.c_str(), 0);
                     }
                 },
             .resolve = nullptr});
        CHECK(file_result.placed.empty());
        CHECK(file_result.files_done == 0);
        CHECK(file_result.errors ==
              Names{"one.jpg: size reported as 0; could not verify the written file"});
        CHECK(fs::exists(to / "one.jpg"));
    }

    // Plain disk: files inside a new folder still write straight under their own names.
    {
        const TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(to);
        make_source(from);

        bool saw_temp_inside = false;
        bool saw_direct_inside = false;
        const TransferResult result = nordend::fs::run_transfer(
            {.kind = TransferKind::copy,
             .source = from,
             .names = {"Trip"},
             .destination = to,
             .threads = 1},
            {},
            {.progress =
                 [&](const TransferProgress& /*progress*/) {
                     std::error_code ignored;
                     for (const fs::directory_entry& entry :
                          fs::recursive_directory_iterator{to, ignored}) {
                         if (!entry.is_regular_file(ignored) || entry.path().parent_path() == to) {
                             continue;
                         }
                         const std::string name = entry.path().filename().string();
                         if (name.starts_with(".nordend-part-")) {
                             saw_temp_inside = true;
                         } else if (name == "big.jpg" || name == "big2.jpg") {
                             saw_direct_inside = true;
                         }
                     }
                 },
             .resolve = nullptr});
        CHECK_FALSE(saw_temp_inside);
        CHECK(saw_direct_inside);
        CHECK(result.errors.empty());
        CHECK(result.placed == Names{"Trip"});
        CHECK(result.files_done == 3);
    }
}

TEST_CASE("transfer: Replace refuses copying or moving a link onto its own target") {
    Answer replace{.resolution = Resolution::replace};

    // Direct absolute/relative link and a chain, for copy, same-disk move and force_copy move.
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        for (const bool force_copy : {false, true}) {
            if (kind == TransferKind::copy && force_copy) {
                continue;
            }
            for (const int mode : {0, 1, 2, 3}) {
                CAPTURE(kind);
                CAPTURE(force_copy);
                CAPTURE(mode);
                const TempDir dir;
                const fs::path a = dir.path / "a";
                const fs::path b = dir.path / "b";
                const fs::path m = dir.path / "m";
                fs::create_directories(a);
                fs::create_directories(b);
                fs::create_directories(m);
                std::ofstream{b / "notes.txt"} << "the only copy";
                if (mode == 0) {
                    fs::create_symlink(b / "notes.txt", a / "notes.txt");
                } else if (mode == 1) {
                    fs::create_symlink("../b/notes.txt", a / "notes.txt");
                } else if (mode == 2) {
                    fs::create_symlink("../b/notes.txt", m / "x");
                    fs::create_symlink("../m/x", a / "notes.txt");
                } else {
                    // Relative target only hits the replaced entry from the destination folder.
                    fs::create_symlink("notes.txt", a / "notes.txt");
                }

                const TransferResult r = nordend::fs::run_transfer({.kind = kind,
                                                                    .source = a,
                                                                    .names = {"notes.txt"},
                                                                    .destination = b,
                                                                    .force_copy = force_copy},
                                                                   {}, replace.callbacks());
                CHECK(r.placed.empty());
                CHECK(r.replaced == 0);
                CHECK(r.files_done == 0);
                CHECK(r.errors == Names{"notes.txt: the link leads to what it would replace"});
                CHECK_FALSE(fs::is_symlink(b / "notes.txt"));
                CHECK(read_file(b / "notes.txt") == "the only copy");
                CHECK(fs::is_symlink(a / "notes.txt"));
            }
        }
    }

    // Inside merged folders (copy and move): both target and source link stay intact.
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        const TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(from / "Trip");
        fs::create_directories(to / "Trip");
        std::ofstream{to / "Trip" / "notes.txt"} << "the only copy";
        fs::create_symlink("../../to/Trip/notes.txt", from / "Trip" / "notes.txt");

        const TransferResult r = nordend::fs::run_transfer(
            {.kind = kind, .source = from, .names = {"Trip"}, .destination = to}, {},
            replace.callbacks());
        CHECK(r.replaced == 0);
        CHECK(r.errors == Names{"Trip/notes.txt: the link leads to what it would replace"});
        CHECK_FALSE(fs::is_symlink(to / "Trip" / "notes.txt"));
        CHECK(read_file(to / "Trip" / "notes.txt") == "the only copy");
        CHECK(fs::is_symlink(from / "Trip" / "notes.txt"));
    }

    // Link to another file: Replace still works for both copy and move.
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        const TempDir dir;
        const fs::path a = dir.path / "a";
        const fs::path b = dir.path / "b";
        const fs::path c = dir.path / "c";
        fs::create_directories(a);
        fs::create_directories(b);
        fs::create_directories(c);
        std::ofstream{b / "notes.txt"} << "old";
        std::ofstream{c / "other.txt"} << "other";
        fs::create_symlink("../c/other.txt", a / "notes.txt");

        const TransferResult r = nordend::fs::run_transfer(
            {.kind = kind, .source = a, .names = {"notes.txt"}, .destination = b}, {},
            replace.callbacks());
        CHECK(r.errors.empty());
        CHECK(r.placed == Names{"notes.txt"});
        CHECK(r.replaced == 1);
        CHECK(fs::is_symlink(b / "notes.txt"));
        CHECK(read_file(b / "notes.txt") == "other");
    }

    // Link to another hard link of the replaced file: Replace is allowed (the other link stays).
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        const TempDir dir;
        const fs::path a = dir.path / "a";
        const fs::path b = dir.path / "b";
        const fs::path c = dir.path / "c";
        fs::create_directories(a);
        fs::create_directories(b);
        fs::create_directories(c);
        std::ofstream{c / "real.txt"} << "shared";
        fs::create_hard_link(c / "real.txt", b / "notes.txt");
        fs::create_symlink(c / "real.txt", a / "notes.txt");

        const TransferResult r = nordend::fs::run_transfer(
            {.kind = kind, .source = a, .names = {"notes.txt"}, .destination = b}, {},
            replace.callbacks());
        CHECK(r.errors.empty());
        CHECK(r.placed == Names{"notes.txt"});
        CHECK(r.replaced == 1);
        CHECK(fs::is_symlink(b / "notes.txt"));
        CHECK(read_file(b / "notes.txt") == "shared");
        CHECK(read_file(c / "real.txt") == "shared");
    }

    // Folder reached via a symlinked directory: Replace still refuses the exact replaced entry.
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        const TempDir dir;
        const fs::path a = dir.path / "a";
        const fs::path b = dir.path / "b";
        const fs::path b_alias = dir.path / "b_alias";
        fs::create_directories(a);
        fs::create_directories(b);
        fs::create_directory_symlink(b, b_alias);
        std::ofstream{b / "notes.txt"} << "the only copy";
        fs::create_symlink("../b_alias/notes.txt", a / "notes.txt");

        const TransferResult r = nordend::fs::run_transfer(
            {.kind = kind, .source = a, .names = {"notes.txt"}, .destination = b}, {},
            replace.callbacks());
        CHECK(r.placed.empty());
        CHECK(r.replaced == 0);
        CHECK(r.errors == Names{"notes.txt: the link leads to what it would replace"});
        CHECK_FALSE(fs::is_symlink(b / "notes.txt"));
        CHECK(read_file(b / "notes.txt") == "the only copy");
    }

    // Link to a case-variant hard link in the same folder (simulates a case-insensitive disk):
    // Replace refuses for both copy and move.
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        const TempDir dir;
        const fs::path a = dir.path / "a";
        const fs::path b = dir.path / "b";
        fs::create_directories(a);
        fs::create_directories(b);
        std::ofstream{b / "notes.txt"} << "the only copy";
        fs::create_hard_link(b / "notes.txt", b / "NOTES.txt");
        fs::create_symlink(b / "NOTES.txt", a / "notes.txt");

        const TransferResult r = nordend::fs::run_transfer(
            {.kind = kind, .source = a, .names = {"notes.txt"}, .destination = b}, {},
            replace.callbacks());
        CHECK(r.placed.empty());
        CHECK(r.replaced == 0);
        CHECK(r.files_done == 0);
        CHECK(r.errors == Names{"notes.txt: the link leads to what it would replace"});
        CHECK_FALSE(fs::is_symlink(b / "notes.txt"));
        CHECK(read_file(b / "notes.txt") == "the only copy");
        CHECK(fs::is_symlink(a / "notes.txt"));
    }
}

TEST_CASE("transfer: skip free-space check when f_blocks is zero") {
    using nordend::fs::DiskSpace;
    using nordend::fs::space_refusal;

    // A file system that reports no block count (e.g. FUSE without statfs): never refused.
    CHECK(space_refusal({.blocks = 0, .available = 0, .fragment_size = 4096}, 5).empty());
    CHECK(space_refusal({.blocks = 0, .available = 0, .fragment_size = 0}, UINT64_MAX).empty());

    // A file system with a block count still refuses when free bytes are smaller than needed.
    CHECK(space_refusal({.blocks = 100, .available = 0, .fragment_size = 4096}, 5)
              .starts_with("Not enough space: "));
    CHECK(space_refusal({.blocks = 100, .available = 1, .fragment_size = 4096}, 4096).empty());
    CHECK(space_refusal({.blocks = 100, .available = 1, .fragment_size = 4096}, 4097)
              .starts_with("Not enough space: "));
    CHECK(space_refusal({.blocks = 100, .available = UINT64_MAX, .fragment_size = 4096}, UINT64_MAX)
              .starts_with("Not enough space: "));
    CHECK(space_refusal({.blocks = 100, .available = UINT64_MAX, .fragment_size = 4096}, 1024)
              .empty());
}

TEST_CASE("transfer: copying a symlink that reports st_size 0 keeps its full target") {
    std::error_code ec;
    const fs::path expected = fs::read_symlink("/proc/self/exe", ec);
    if (ec || expected.empty()) {
        return;
    }
    const TempDir dir;
    const fs::path to = dir.path / "to";
    fs::create_directories(to);

    const TransferResult result = nordend::fs::run_transfer(
        {.kind = TransferKind::copy, .source = "/proc/self", .names = {"exe"}, .destination = to},
        {}, {});
    CHECK(result.refused.empty());
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"exe"});
    CHECK(fs::is_symlink(to / "exe"));
    CHECK(fs::read_symlink(to / "exe") == expected);
}

TEST_CASE("transfer: gvfs WebDAV, Samba and FTP shares lose invented execute bits") {
    for (const std::string_view share_name : {
             "dav:host=cloud.example,ssl=false",
             "dav:host=cloud.example,ssl=true,prefix=%2Fdav",
             "davs:host=cloud.example",
             "dav+sd:host=Cloud._webdav._tcp.local",
             "davs+sd:host=Cloud._webdavs._tcp.local",
             "smb-share:server=nas,share=photos",
             "ftp:host=ftp.example",
             "ftps:host=ftp.example,port=2121",
             "ftpis:host=ftp.example",
         }) {
        CAPTURE(share_name);
        const TempDir dir;
        const fs::path gvfs = dir.path / "gvfs";
        const fs::path share = gvfs / share_name;
        const fs::path to = dir.path / "to";
        fs::create_directories(share / "Album" / "Sub");
        fs::create_directories(to);

        const auto write_mode = [](const fs::path& file, std::string_view text, mode_t mode) {
            std::ofstream{file} << text;
            REQUIRE(::chmod(file.c_str(), mode) == 0);
        };
        write_mode(share / "loose.txt", "loose", 0750);
        write_mode(share / "readonly.txt", "ro", 0500);
        write_mode(share / "P1.ORF", "raw", 0700);
        write_mode(share / "P1.ORF.xmp", "sidecar", 0755);
        write_mode(share / "Album" / "Sub" / "pic.jpg", "pic", 0755);
        REQUIRE(::chmod((share / "Album").c_str(), 0755) == 0);
        REQUIRE(::chmod((share / "Album" / "Sub").c_str(), 0700) == 0);

        const timespec when{.tv_sec = 1794744000, .tv_nsec = 0};
        const std::array<timespec, 2> times{when, when};
        REQUIRE(::utimensat(AT_FDCWD, (share / "loose.txt").c_str(), times.data(), 0) == 0);

        const fs::path table = table_of(dir.path, gvfs, "fuse.gvfsd-fuse");
        const TransferResult result =
            nordend::fs::run_transfer({.kind = TransferKind::copy,
                                       .source = share,
                                       .names = {"loose.txt", "readonly.txt", "P1.ORF", "Album"},
                                       .destination = to,
                                       .mount_table = table},
                                      {}, {});
        CHECK(result.refused.empty());
        CHECK(result.errors.empty());

        const struct stat loose = stat_of(to / "loose.txt");
        CHECK((loose.st_mode & 0777U) == 0640U);
        CHECK(loose.st_mtim.tv_sec == when.tv_sec);
        CHECK((stat_of(to / "readonly.txt").st_mode & 0777U) == 0400U);
        CHECK((stat_of(to / "P1.ORF").st_mode & 0777U) == 0600U);
        CHECK((stat_of(to / "P1.ORF.xmp").st_mode & 0777U) == 0644U);
        CHECK((stat_of(to / "Album" / "Sub" / "pic.jpg").st_mode & 0777U) == 0644U);
        // Folder enter bits stay untouched.
        CHECK((stat_of(to / "Album").st_mode & 0777U) == 0755U);
        CHECK((stat_of(to / "Album" / "Sub").st_mode & 0777U) == 0700U);
    }
}

TEST_CASE("transfer: Merge and Keep both from a gvfs share strip execute bits too") {
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    const fs::path share = gvfs / "smb-share:server=nas,share=work";
    const fs::path to = dir.path / "to";
    fs::create_directories(share / "Album" / "Inner");
    fs::create_directories(to / "Album");

    std::ofstream{share / "notes.txt"} << "fresh";
    REQUIRE(::chmod((share / "notes.txt").c_str(), 0700) == 0);
    std::ofstream{share / "Album" / "new.jpg"} << "img";
    REQUIRE(::chmod((share / "Album" / "new.jpg").c_str(), 0755) == 0);
    std::ofstream{share / "Album" / "new.jpg.xmp"} << "xmp";
    REQUIRE(::chmod((share / "Album" / "new.jpg.xmp").c_str(), 0700) == 0);
    std::ofstream{share / "Album" / "Inner" / "deep.txt"} << "deep";
    REQUIRE(::chmod((share / "Album" / "Inner" / "deep.txt").c_str(), 0750) == 0);
    REQUIRE(::chmod((share / "Album" / "Inner").c_str(), 0755) == 0);

    std::ofstream{to / "notes.txt"} << "old";
    std::ofstream{to / "Album" / "old.txt"} << "keep";

    const fs::path table = table_of(dir.path, gvfs, "fuse.gvfsd-fuse");

    Answer keep{.resolution = Resolution::keep_both};
    const TransferResult kept = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                           .source = share,
                                                           .names = {"notes.txt"},
                                                           .destination = to,
                                                           .mount_table = table},
                                                          {}, keep.callbacks());
    CHECK(kept.errors.empty());
    CHECK((stat_of(to / "notes 2.txt").st_mode & 0777U) == 0600U);

    Answer merge{.resolution = Resolution::replace};
    const TransferResult merged = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                             .source = share,
                                                             .names = {"Album"},
                                                             .destination = to,
                                                             .mount_table = table},
                                                            {}, merge.callbacks());
    CHECK(merged.errors.empty());
    CHECK(read_file(to / "Album" / "old.txt") == "keep");
    CHECK((stat_of(to / "Album" / "new.jpg").st_mode & 0777U) == 0644U);
    CHECK((stat_of(to / "Album" / "new.jpg.xmp").st_mode & 0777U) == 0600U);
    CHECK((stat_of(to / "Album" / "Inner").st_mode & 0777U) == 0755U);
    CHECK((stat_of(to / "Album" / "Inner" / "deep.txt").st_mode & 0777U) == 0640U);
}

TEST_CASE("transfer: sftp, phones, kio-fuse, local disks, cifs and NFS keep execute bits") {
    const auto check_kept = [](std::string_view fs_type, std::string_view sub_path) {
        CAPTURE(fs_type);
        CAPTURE(sub_path);
        const TempDir dir;
        const fs::path mount_root = dir.path / "mnt";
        const fs::path src = sub_path.empty() ? mount_root : mount_root / sub_path;
        const fs::path to = dir.path / "to";
        fs::create_directories(src);
        fs::create_directories(to);
        std::ofstream{src / "run.sh"} << "#!/bin/sh\n";
        REQUIRE(::chmod((src / "run.sh").c_str(), 0755) == 0);

        const fs::path table = table_of(dir.path, mount_root, fs_type);
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                                 .source = src,
                                                                 .names = {"run.sh"},
                                                                 .destination = to,
                                                                 .mount_table = table},
                                                                {}, {});
        CHECK(result.refused.empty());
        CHECK(result.errors.empty());
        CHECK((stat_of(to / "run.sh").st_mode & 0777U) == 0755U);
    };

    check_kept("fuse.gvfsd-fuse", "sftp:host=box,user=me");
    check_kept("fuse.gvfsd-fuse", "mtp:host=Google_Pixel_8");
    check_kept("fuse.gvfsd-fuse", "gphoto2:host=usb%3A001%2C004");
    check_kept("fuse.gvfsd-fuse", "afc:host=iphone");
    check_kept("fuse.kio-fuse", "webdav/cloud");
    check_kept("fuse.kio-fuse", "smb/nas/share");
    check_kept("fuse.mtpfs", "");
    check_kept("fuse.gphotofs", "");
    check_kept("fuse.ifuse", "");
    check_kept("vfat", "");
    check_kept("exfat", "");
    check_kept("ntfs3", "");
    check_kept("fuseblk", "");
    check_kept("ext4", "");
    check_kept("btrfs", "");
    check_kept("cifs", "");
    check_kept("smb3", "");
    check_kept("nfs", "");
    check_kept("nfs4", "");
}

TEST_CASE("transfer: malformed share names, local lookalikes, symlinks and gvfs root") {
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    fs::create_directories(gvfs);
    const fs::path table = table_of(dir.path, gvfs, "fuse.gvfsd-fuse");

    // Malformed share names without a known type before ':' keep execute bits.
    int bad_index = 0;
    for (const std::string_view bad : {"dav", "dav:", ":host=cloud", "DAV:host=cloud",
                                       "smb:server=nas,share=x", "ftp2:host=x"}) {
        CAPTURE(bad);
        const fs::path src = gvfs / bad;
        const fs::path out = dir.path / std::format("out-bad-{}", ++bad_index);
        fs::create_directories(src);
        fs::create_directories(out);
        std::ofstream{src / "tool"} << "bin";
        REQUIRE(::chmod((src / "tool").c_str(), 0755) == 0);
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                                 .source = src,
                                                                 .names = {"tool"},
                                                                 .destination = out,
                                                                 .mount_table = table},
                                                                {}, {});
        CHECK(result.errors.empty());
        CHECK((stat_of(out / "tool").st_mode & 0777U) == 0755U);
    }

    // A local folder named like a share keeps execute bits untouched.
    const fs::path lookalike = dir.path / "smb-share:server=nas,share=x";
    const fs::path out_local = dir.path / "out-local";
    fs::create_directories(lookalike);
    fs::create_directories(out_local);
    std::ofstream{lookalike / "tool"} << "bin";
    REQUIRE(::chmod((lookalike / "tool").c_str(), 0755) == 0);
    const TransferResult local_res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                                .source = lookalike,
                                                                .names = {"tool"},
                                                                .destination = out_local,
                                                                .mount_table = table},
                                                               {}, {});
    CHECK(local_res.errors.empty());
    CHECK((stat_of(out_local / "tool").st_mode & 0777U) == 0755U);

    // Copying via a local symlink to a gvfs share still strips execute bits.
    const fs::path smb = gvfs / "smb-share:server=nas,share=x";
    const fs::path sftp = gvfs / "sftp:host=box";
    fs::create_directories(smb);
    fs::create_directories(sftp);
    std::ofstream{smb / "doc.txt"} << "smb";
    REQUIRE(::chmod((smb / "doc.txt").c_str(), 0755) == 0);
    std::ofstream{sftp / "run.sh"} << "sftp";
    REQUIRE(::chmod((sftp / "run.sh").c_str(), 0755) == 0);
    const fs::path link = dir.path / "nas-link";
    fs::create_directory_symlink(smb, link);

    const fs::path out_link = dir.path / "out-link";
    fs::create_directories(out_link);
    const TransferResult link_res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                               .source = link,
                                                               .names = {"doc.txt"},
                                                               .destination = out_link,
                                                               .mount_table = table},
                                                              {}, {});
    CHECK(link_res.errors.empty());
    CHECK((stat_of(out_link / "doc.txt").st_mode & 0777U) == 0644U);

    // Copying both an smb-share and an sftp share from the gvfs root separates their types.
    const fs::path out_root = dir.path / "out-root";
    fs::create_directories(out_root);
    const TransferResult root_res =
        nordend::fs::run_transfer({.kind = TransferKind::copy,
                                   .source = gvfs,
                                   .names = {"smb-share:server=nas,share=x", "sftp:host=box"},
                                   .destination = out_root,
                                   .mount_table = table},
                                  {}, {});
    CHECK(root_res.errors.empty());
    CHECK((stat_of(out_root / "smb-share:server=nas,share=x" / "doc.txt").st_mode & 0777U) ==
          0644U);
    CHECK((stat_of(out_root / "smb-share:server=nas,share=x").st_mode & S_IXUSR) != 0);
    CHECK((stat_of(out_root / "sftp:host=box" / "run.sh").st_mode & 0777U) == 0755U);
}

TEST_CASE("transfer: deeply nested folders copy, move and merge on a worker thread") {
    constexpr int kDepth = 200;
    fs::path rel;
    for (int i = 0; i < kDepth; ++i) {
        rel /= "d";
    }
    const auto on_thread = [](const TransferRequest& request,
                              const TransferCallbacks& callbacks = {}) {
        TransferResult result;
        std::thread worker{[&] { result = nordend::fs::run_transfer(request, {}, callbacks); }};
        worker.join();
        return result;
    };

    const TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from / rel);
    fs::create_directories(to);
    std::ofstream{from / rel / "f"} << "deep";

    SUBCASE("copy") {
        const TransferResult result = on_thread(
            {.kind = TransferKind::copy, .source = from, .names = {"d"}, .destination = to});
        CHECK(result.errors.empty());
        CHECK(read_file(to / rel / "f") == "deep");
    }
    SUBCASE("move with force_copy") {
        const TransferResult result = on_thread({.kind = TransferKind::move,
                                                 .source = from,
                                                 .names = {"d"},
                                                 .destination = to,
                                                 .force_copy = true});
        CHECK(result.errors.empty());
        CHECK_FALSE(fs::exists(from / "d"));
        CHECK(read_file(to / rel / "f") == "deep");
    }
    SUBCASE("merge") {
        fs::create_directories(to / rel);
        std::ofstream{to / rel / "keep"} << "keep";
        Answer replace{.resolution = Resolution::replace};
        const TransferResult result = on_thread(
            {.kind = TransferKind::copy, .source = from, .names = {"d"}, .destination = to},
            replace.callbacks());
        CHECK(result.errors.empty());
        CHECK(replace.asked == 1);
        CHECK(read_file(to / rel / "f") == "deep");
        CHECK(read_file(to / rel / "keep") == "keep");
    }
}

TEST_CASE("transfer: moving off a share sets originals aside and leaves nothing hidden") {
    Tree t;
    const TempDir elsewhere;
    const fs::path table = table_of(elsewhere.path, t.from, "nfs4");
    const TransferResult result =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = t.from,
                                   .names = {"notes.txt", "P1.ORF", "link", "Trip"},
                                   .destination = t.to,
                                   .force_copy = true,
                                   .mount_table = table},
                                  {}, {});
    CHECK(result.refused.empty());
    CHECK(result.errors.empty());
    CHECK(result.placed == Names{"notes.txt", "P1.ORF", "link", "Trip"});
    CHECK(listing(t.from).empty());
    CHECK(listing(t.to) ==
          Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "Trip", "link", "notes.txt"});
    CHECK(read_file(t.to / "notes.txt") == "notes.txt");
    CHECK(read_file(t.to / "P1.ORF") == "P1.ORF");
    CHECK(read_file(t.to / "P1.ORF.xmp") == "P1.ORF.xmp");
    CHECK(read_file(t.to / "P1_01.ORF.xmp") == "P1_01.ORF.xmp");
    CHECK(fs::read_symlink(t.to / "link") == "notes.txt");
    CHECK(listing(t.to / "Trip") == Names{"a.jpg", "deep"});
    CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
}

TEST_CASE("transfer: finish_aside unlinks unchanged files and restores changed or stuck ones") {
    const TempDir dir;
    const std::string name = "notes.txt";
    const std::string hidden = ".nordend-rename-01234567";
    std::ofstream{dir.path / name} << "original";
    const struct stat seen = stat_of(dir.path / name);
    fs::rename(dir.path / name, dir.path / hidden);

    const int at = open(dir.path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    REQUIRE(at >= 0);

    SUBCASE("unchanged file is removed") {
        CHECK(nordend::fs::finish_aside(at, name, hidden, seen).empty());
        CHECK(listing(dir.path).empty());
    }
    SUBCASE("changed size restores the file under its name") {
        std::ofstream{dir.path / hidden} << "longer contents";
        CHECK(nordend::fs::finish_aside(at, name, hidden, seen) == "changed while being copied");
        CHECK(listing(dir.path) == Names{name});
        CHECK(read_file(dir.path / name) == "longer contents");
    }
    SUBCASE("same size with a newer mtime restores the file under its name") {
        std::ofstream{dir.path / hidden} << "ORIGINAL";
        const std::array<timespec, 2> times{
            seen.st_atim,
            timespec{.tv_sec = seen.st_mtim.tv_sec + 10, .tv_nsec = seen.st_mtim.tv_nsec}};
        CHECK(utimensat(AT_FDCWD, (dir.path / hidden).c_str(), times.data(), 0) == 0);
        CHECK(nordend::fs::finish_aside(at, name, hidden, seen) == "changed while being copied");
        CHECK(listing(dir.path) == Names{name});
        CHECK(read_file(dir.path / name) == "ORIGINAL");
    }
    SUBCASE("taken original name keeps both files with their contents") {
        std::ofstream{dir.path / hidden} << "updated original";
        std::ofstream{dir.path / name} << "newcomer";
        CHECK(nordend::fs::finish_aside(at, name, hidden, seen) == "changed while being copied");
        CHECK(listing(dir.path) == Names{"notes 2.txt", "notes.txt"});
        CHECK(read_file(dir.path / name) == "newcomer");
        CHECK(read_file(dir.path / "notes 2.txt") == "updated original");
    }
    SUBCASE("taken original name without RENAME_NOREPLACE keeps both files") {
        std::ofstream{dir.path / hidden} << "updated original";
        std::ofstream{dir.path / name} << "newcomer";
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& /*from*/, const std::string& /*to*/, unsigned flags) {
            return (flags & RENAME_NOREPLACE) != 0U ? EOPNOTSUPP : 0;
        };
        CHECK(nordend::fs::finish_aside(at, name, hidden, seen) == "changed while being copied");
        CHECK(listing(dir.path) == Names{"notes 2.txt", "notes.txt"});
        CHECK(read_file(dir.path / name) == "newcomer");
        CHECK(read_file(dir.path / "notes 2.txt") == "updated original");
    }
    SUBCASE("read-only folder leaves the hidden file and reports where it stayed") {
        if (geteuid() != 0) {
            fs::permissions(dir.path, fs::perms::owner_read | fs::perms::owner_exec);
            const std::string error = nordend::fs::finish_aside(at, name, hidden, seen);
            fs::permissions(dir.path, fs::perms::owner_all);
            CHECK(error == std::format("{}; “{}” could not be named “{}” again",
                                       std::make_error_code(std::errc::permission_denied).message(),
                                       hidden, name));
            CHECK(listing(dir.path) == Names{hidden});
            CHECK(read_file(dir.path / hidden) == "original");
        }
    }
    close(at);
}

TEST_CASE("transfer: share rejecting hidden renames still removes an unchanged original") {
    for (const int code : {ENOENT, EACCES}) {
        CAPTURE(code);
        Tree t;
        const TempDir elsewhere;
        const fs::path table = table_of(elsewhere.path, t.from, "nfs4");
        std::atomic<int> blocked{0};
        nordend::test::RenameProbe probe;
        probe.before = [&](const std::string& /*from*/, const std::string& to, unsigned /*flags*/) {
            if (to.starts_with(".nordend-rename-")) {
                ++blocked;
                return code;
            }
            return 0;
        };
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = t.from,
                                                                 .names = {"notes.txt", "Trip"},
                                                                 .destination = t.to,
                                                                 .force_copy = true,
                                                                 .mount_table = table},
                                                                {}, {});
        CHECK(blocked == 3);
        CHECK(result.refused.empty());
        CHECK(result.errors.empty());
        CHECK(listing(t.from) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "link"});
        CHECK(read_file(t.to / "notes.txt") == "notes.txt");
        CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
    }
}

TEST_CASE("transfer: share rejecting hidden renames keeps a replaced original") {
    SUBCASE("loose file") {
        for (const int code : {ENOENT, EACCES}) {
            CAPTURE(code);
            Tree t;
            const TempDir elsewhere;
            const fs::path table = table_of(elsewhere.path, t.from, "nfs4");
            const fs::path original = t.from / "notes.txt";
            std::atomic<int> blocked{0};
            nordend::test::RenameProbe probe;
            probe.before = [&](const std::string& from, const std::string& to, unsigned /*flags*/) {
                if (from == "notes.txt" && to.starts_with(".nordend-rename-")) {
                    ++blocked;
                    fs::remove(original);
                    std::ofstream{original} << "newer version";
                    return code;
                }
                return 0;
            };
            const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                     .source = t.from,
                                                                     .names = {"notes.txt"},
                                                                     .destination = t.to,
                                                                     .force_copy = true,
                                                                     .mount_table = table},
                                                                    {}, {});
            CHECK(blocked == 1);
            CHECK(result.refused.empty());
            CHECK(result.errors == Names{"notes.txt: changed while being copied"});
            CHECK(read_file(original) == "newer version");
            CHECK(read_file(t.to / "notes.txt") == "notes.txt");
        }
    }
    SUBCASE("file inside a moved folder") {
        for (const int code : {ENOENT, EACCES}) {
            CAPTURE(code);
            Tree t;
            const TempDir elsewhere;
            const fs::path table = table_of(elsewhere.path, t.from, "nfs4");
            const fs::path original = t.from / "Trip" / "deep" / "b.jpg";
            std::atomic<int> blocked{0};
            nordend::test::RenameProbe probe;
            probe.before = [&](const std::string& from, const std::string& to, unsigned /*flags*/) {
                if (from == "b.jpg" && to.starts_with(".nordend-rename-")) {
                    ++blocked;
                    fs::remove(original);
                    std::ofstream{original} << "newer version";
                    return code;
                }
                return 0;
            };
            const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                     .source = t.from,
                                                                     .names = {"Trip"},
                                                                     .destination = t.to,
                                                                     .force_copy = true,
                                                                     .mount_table = table},
                                                                    {}, {});
            CHECK(blocked == 1);
            CHECK(result.refused.empty());
            CHECK(result.errors == Names{"Trip/deep/b.jpg: changed while being copied"});
            CHECK(read_file(original) == "newer version");
            CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
            CHECK_FALSE(fs::exists(t.from / "Trip" / "a.jpg"));
        }
    }
}

TEST_CASE("transfer retry: folder with one unreadable file copies or moves only that file") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    for (const TransferKind kind : {TransferKind::copy, TransferKind::move}) {
        CAPTURE(kind);
        Tree t;
        const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
        std::ofstream{locked} << "secret";
        fs::permissions(locked, fs::perms::none);

        const TransferRequest request{.kind = kind,
                                      .source = t.from,
                                      .names = {"Trip"},
                                      .destination = t.to,
                                      .force_copy = true};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(locked, fs::perms::owner_all);

        REQUIRE(first.errors.size() == 1);
        REQUIRE(first.failed == std::vector<PlacedItem>{
                                    {.from = locked, .to = t.to / "Trip" / "deep" / "locked.jpg"}});
        // Modify an already copied file to prove retry does not touch it.
        std::ofstream{t.to / "Trip" / "a.jpg"} << "edited";

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        CHECK(retries.front().source == t.from);
        CHECK(retries.front().destination == t.to / "Trip" / "deep");
        CHECK(retries.front().names == Names{"Trip/deep/locked.jpg"});
        CHECK(retries.front().new_names.empty());
        CHECK(retries.front().skip_taken_sidecars);
        CHECK_FALSE(retries.front().make_destination);

        Answer ask{.resolution = Resolution::skip};
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, ask.callbacks());
        CHECK(ask.asked == 0);
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(second.files_done == 1);
        CHECK(read_file(t.to / "Trip" / "deep" / "locked.jpg") == "secret");
        CHECK(read_file(t.to / "Trip" / "a.jpg") == "edited");
        if (kind == TransferKind::move) {
            CHECK_FALSE(fs::exists(t.from / "Trip"));
            CHECK(fs::exists(t.from));
        } else {
            CHECK(fs::exists(locked));
        }
    }
}

TEST_CASE("transfer retry: unreadable folder records the folder and retries cleanly") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    SUBCASE("nested folder") {
        Tree t;
        const fs::path secret = t.from / "Trip" / "secret";
        fs::create_directories(secret);
        std::ofstream{secret / "doc.txt"} << "hidden";
        fs::permissions(secret, fs::perms::none);

        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"Trip"}, .destination = t.to};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(secret, fs::perms::owner_all);

        REQUIRE(first.errors.size() == 1);
        CHECK(first.failed ==
              std::vector<PlacedItem>{{.from = secret, .to = t.to / "Trip" / "secret"}});
        CHECK_FALSE(fs::exists(t.to / "Trip" / "secret"));
        CHECK(read_file(t.to / "Trip" / "a.jpg") == "Trip/a.jpg");

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        Answer ask{.resolution = Resolution::skip};
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, ask.callbacks());
        CHECK(ask.asked == 0);
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(t.to / "Trip" / "secret" / "doc.txt") == "hidden");
    }
    SUBCASE("top-level folder") {
        Tree t;
        fs::permissions(t.from / "Trip", fs::perms::none);
        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"Trip"}, .destination = t.to};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(t.from / "Trip", fs::perms::owner_all);

        REQUIRE(first.errors.size() == 1);
        CHECK(first.failed ==
              std::vector<PlacedItem>{{.from = t.from / "Trip", .to = t.to / "Trip"}});
        CHECK_FALSE(fs::exists(t.to / "Trip"));

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK(second.errors.empty());
        CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
    }
}

TEST_CASE("transfer retry: top-level error retries from source to destination") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Tree t;
    fs::permissions(t.to, fs::perms::owner_read | fs::perms::owner_exec);
    const TransferRequest request{.kind = TransferKind::copy,
                                  .source = t.from,
                                  .names = {"notes.txt", "Trip"},
                                  .destination = t.to};
    const TransferResult first = nordend::fs::run_transfer(request, {}, {});
    fs::permissions(t.to, fs::perms::owner_all);

    REQUIRE(first.errors.size() == 2);
    CHECK(first.failed ==
          std::vector<PlacedItem>{{.from = t.from / "Trip", .to = t.to / "Trip"},
                                  {.from = t.from / "notes.txt", .to = t.to / "notes.txt"}});

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 1);
    CHECK(retries.front().source == t.from);
    CHECK(retries.front().destination == t.to);
    CHECK(retries.front().names == Names{"Trip", "notes.txt"});
    const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
    CHECK(second.errors.empty());
    CHECK(read_file(t.to / "notes.txt") == "notes.txt");
    CHECK(read_file(t.to / "Trip" / "deep" / "b.jpg") == "Trip/deep/b.jpg");
}

TEST_CASE("transfer retry: Keep both keeps the chosen target name on retry") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Tree t;
    std::ofstream{t.to / "notes.txt"} << "existing";
    fs::permissions(t.from / "notes.txt", fs::perms::none);
    const TransferRequest request{
        .kind = TransferKind::copy, .source = t.from, .names = {"notes.txt"}, .destination = t.to};
    Answer keep{.resolution = Resolution::keep_both};
    const TransferResult first = nordend::fs::run_transfer(request, {}, keep.callbacks());
    fs::permissions(t.from / "notes.txt", fs::perms::owner_all);

    CHECK(keep.asked == 1);
    REQUIRE(first.failed ==
            std::vector<PlacedItem>{{.from = t.from / "notes.txt", .to = t.to / "notes 2.txt"}});

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 1);
    CHECK(retries.front().new_names ==
          std::map<std::string, std::string>{{"notes.txt", "notes 2.txt"}});

    Answer ask{.resolution = Resolution::skip};
    const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, ask.callbacks());
    CHECK(ask.asked == 0);
    CHECK(second.errors.empty());
    CHECK(read_file(t.to / "notes.txt") == "existing");
    CHECK(read_file(t.to / "notes 2.txt") == "notes.txt");
}

TEST_CASE("transfer retry: FAT-renamed files keep their target names on retry") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Tree t;
    const TempDir elsewhere;
    const fs::path table = table_of(elsewhere.path, t.to, "vfat");
    fs::create_directories(t.from / "02:11" / "sub?");
    const fs::path deep_bad = t.from / "02:11" / "sub?" / "a<b>.";
    std::ofstream{deep_bad} << "deep";
    std::ofstream{t.from / "02:11" / "sub?" / "ok.txt"} << "ok";
    const fs::path loose_bad = t.from / "x:y.txt";
    std::ofstream{loose_bad} << "loose";
    fs::permissions(deep_bad, fs::perms::none);
    fs::permissions(loose_bad, fs::perms::none);

    const TransferRequest request{.kind = TransferKind::copy,
                                  .source = t.from,
                                  .names = {"02:11", "x:y.txt"},
                                  .destination = t.to,
                                  .mount_table = table};
    const TransferResult first = nordend::fs::run_transfer(request, {}, {});
    fs::permissions(deep_bad, fs::perms::owner_all);
    fs::permissions(loose_bad, fs::perms::owner_all);

    REQUIRE(first.failed.size() == 2);
    CHECK(std::ranges::contains(
        first.failed, PlacedItem{.from = deep_bad, .to = t.to / "02_11" / "sub_" / "a_b__"}));
    CHECK(
        std::ranges::contains(first.failed, PlacedItem{.from = loose_bad, .to = t.to / "x_y.txt"}));

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 2);
    for (const TransferRequest& retry : retries) {
        const TransferResult second = nordend::fs::run_transfer(retry, {}, {});
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
    }
    CHECK(read_file(t.to / "02_11" / "sub_" / "a_b__") == "deep");
    CHECK(read_file(t.to / "x_y.txt") == "loose");
}

TEST_CASE("transfer retry: sidecars keep their target names when they or their photo fail") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    SUBCASE("sidecar fails after Keep both") {
        Tree t;
        std::ofstream{t.to / "P1.ORF"} << "old";
        fs::permissions(t.from / "P1.ORF.xmp", fs::perms::none);

        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"P1.ORF"}, .destination = t.to};
        Answer keep{.resolution = Resolution::keep_both};
        const TransferResult first = nordend::fs::run_transfer(request, {}, keep.callbacks());
        fs::permissions(t.from / "P1.ORF.xmp", fs::perms::owner_all);

        REQUIRE(first.failed == std::vector<PlacedItem>{
                                    {.from = t.from / "P1.ORF.xmp", .to = t.to / "P1 2.ORF.xmp"}});
        CHECK(read_file(t.to / "P1 2.ORF") == "P1.ORF");
        CHECK(read_file(t.to / "P1 2_01.ORF.xmp") == "P1_01.ORF.xmp");

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        Answer ask{.resolution = Resolution::skip};
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, ask.callbacks());
        CHECK(ask.asked == 0);
        CHECK(second.errors.empty());
        CHECK(read_file(t.to / "P1 2.ORF.xmp") == "P1.ORF.xmp");
    }
    SUBCASE("photo fails and retry brings its sidecars along") {
        Tree t;
        fs::permissions(t.from / "P1.ORF", fs::perms::none);
        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"P1.ORF"}, .destination = t.to};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(t.from / "P1.ORF", fs::perms::owner_all);

        REQUIRE(first.failed ==
                std::vector<PlacedItem>{
                    {.from = t.from / "P1.ORF", .to = t.to / "P1.ORF"},
                    {.from = t.from / "P1.ORF.xmp", .to = t.to / "P1.ORF.xmp"},
                    {.from = t.from / "P1_01.ORF.xmp", .to = t.to / "P1_01.ORF.xmp"}});
        CHECK(listing(t.to).empty());

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK(second.errors.empty());
        CHECK(listing(t.to) == Names{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp"});
    }
    SUBCASE("photo fails inside copied folder while its sidecar already arrived") {
        Tree t;
        const fs::path photo = t.from / "Trip" / "P1.ORF";
        const fs::path sidecar = t.from / "Trip" / "P1.ORF.xmp";
        std::ofstream{photo} << "raw";
        std::ofstream{sidecar} << "xmp";
        fs::permissions(photo, fs::perms::none);

        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"Trip"}, .destination = t.to};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(photo, fs::perms::owner_all);

        REQUIRE(first.failed ==
                std::vector<PlacedItem>{{.from = photo, .to = t.to / "Trip" / "P1.ORF"}});
        // Edit the sidecar in the destination to verify retry neither prompts nor overwrites it.
        std::ofstream{t.to / "Trip" / "P1.ORF.xmp"} << "edited";

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        Answer ask{.resolution = Resolution::skip};
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, ask.callbacks());
        CHECK(ask.asked == 0);
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(t.to / "Trip" / "P1.ORF") == "raw");
        CHECK(read_file(t.to / "Trip" / "P1.ORF.xmp") == "edited");
    }
    SUBCASE("photo fails after Replace and retry replaces its sidecars too") {
        Tree t;
        std::ofstream{t.to / "P1.ORF"} << "old raw";
        std::ofstream{t.to / "P1.ORF.xmp"} << "old xmp";
        fs::permissions(t.from / "P1.ORF", fs::perms::none);

        const TransferRequest request{
            .kind = TransferKind::copy, .source = t.from, .names = {"P1.ORF"}, .destination = t.to};
        Answer replace{.resolution = Resolution::replace};
        const TransferResult first = nordend::fs::run_transfer(request, {}, replace.callbacks());
        fs::permissions(t.from / "P1.ORF", fs::perms::owner_all);

        REQUIRE(first.failed ==
                std::vector<PlacedItem>{
                    {.from = t.from / "P1.ORF", .to = t.to / "P1.ORF"},
                    {.from = t.from / "P1.ORF.xmp", .to = t.to / "P1.ORF.xmp"},
                    {.from = t.from / "P1_01.ORF.xmp", .to = t.to / "P1_01.ORF.xmp"}});

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, replace.callbacks());
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(t.to / "P1.ORF") == "P1.ORF");
        CHECK(read_file(t.to / "P1.ORF.xmp") == "P1.ORF.xmp");
        CHECK(read_file(t.to / "P1_01.ORF.xmp") == "P1_01.ORF.xmp");
    }
}

TEST_CASE("transfer retry: non-retryable errors do not enter failed") {
    SUBCASE("special file at top level and inside a folder") {
        Tree t;
        REQUIRE(::mkfifo((t.from / "pipe").c_str(), 0600) == 0);
        REQUIRE(::mkfifo((t.from / "Trip" / "inner_pipe").c_str(), 0600) == 0);
        const TransferResult result = t.run(TransferKind::copy, {"pipe", "Trip"});
        CHECK(result.errors.size() == 2);
        CHECK(result.failed.empty());
    }
    SUBCASE("file instead of folder, rclone replace, phone replace, link to target") {
        Tree t;
        fs::create_directories(t.to / "notes.txt");
        Answer replace{.resolution = Resolution::replace};
        const TransferResult wrong_type =
            t.run(TransferKind::copy, {"notes.txt"}, replace.callbacks());
        CHECK(wrong_type.errors.size() == 1);
        CHECK(wrong_type.failed.empty());

        Tree r;
        const TempDir elsewhere;
        std::ofstream{r.to / "notes.txt"} << "old";
        const TransferResult rclone_res =
            r.run(TransferKind::copy, {"notes.txt"}, replace.callbacks(), false, {},
                  table_of(elsewhere.path, r.to, "fuse.rclone"));
        CHECK(rclone_res.errors.size() == 1);
        CHECK(rclone_res.failed.empty());

        const TransferResult phone_res =
            r.run(TransferKind::copy, {"notes.txt"}, replace.callbacks(), false, {},
                  table_of(elsewhere.path, r.to, "fuse.gvfsd-fuse"));
        CHECK(phone_res.errors.size() == 1);
        CHECK(phone_res.failed.empty());

        Tree s;
        std::ofstream{s.to / "target.txt"} << "keep";
        fs::create_symlink(s.to / "target.txt", s.from / "target.txt");
        const TransferResult link_res =
            s.run(TransferKind::copy, {"target.txt"}, replace.callbacks());
        CHECK(link_res.errors.size() == 1);
        CHECK(link_res.failed.empty());
    }
    SUBCASE("undo and archive requests never record failed") {
        Tree t;
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& /*from*/, const std::string& /*to*/,
                          unsigned /*flags*/) { return EACCES; };
        const TransferResult undo_res = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                   .source = t.from,
                                                                   .names = {"notes.txt"},
                                                                   .destination = t.to,
                                                                   .undo = true},
                                                                  {}, {});
        CHECK_FALSE(undo_res.errors.empty());
        CHECK(undo_res.failed.empty());
        CHECK(
            nordend::fs::retry_requests({.kind = TransferKind::move,
                                         .source = t.from,
                                         .names = {"notes.txt"},
                                         .destination = t.to,
                                         .undo = true},
                                        {{.from = t.from / "notes.txt", .to = t.to / "notes.txt"}})
                .empty());

        const TransferResult archive_res = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                                      .source = t.from,
                                                                      .names = {"notes.txt"},
                                                                      .destination = t.to,
                                                                      .from_archive = true},
                                                                     {}, {});
        CHECK_FALSE(archive_res.errors.empty());
        CHECK(archive_res.failed.empty());
    }
}

TEST_CASE("transfer retry: more than 10 000 failures clears the list and keeps it empty") {
    CHECK(TransferRequest{}.most_failed == 10'000);

    Tree t;
    Names names;
    for (int i = 0; i < 5; ++i) {
        const std::string name = std::format("f{}.txt", i);
        std::ofstream{t.from / name} << i;
        names.push_back(name);
    }
    nordend::test::RenameProbe probe;
    probe.before = [](const std::string& /*from*/, const std::string& /*to*/, unsigned /*flags*/) {
        return EIO;
    };

    const TransferResult within =
        nordend::fs::run_transfer({.kind = TransferKind::move,
                                   .source = t.from,
                                   .names = {"f0.txt", "f1.txt", "f2.txt"},
                                   .destination = t.to,
                                   .most_failed = 3},
                                  {}, {});
    CHECK(within.errors.size() == 3);
    CHECK(within.failed.size() == 3);

    const TransferResult over = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                           .source = t.from,
                                                           .names = names,
                                                           .destination = t.to,
                                                           .most_failed = 3},
                                                          {}, {});
    CHECK(over.errors.size() == 5);
    CHECK(over.failed.empty());
}

TEST_CASE("transfer retry: cancelled transfer clears failed") {
    Tree t;
    std::ofstream{t.from / "a.txt"} << "a";
    std::ofstream{t.from / "b.txt"} << "b";
    CancelToken token;
    int seen = 0;
    nordend::test::RenameProbe probe;
    probe.before = [&](const std::string& /*from*/, const std::string& /*to*/, unsigned /*flags*/) {
        if (++seen == 1) {
            token.cancel();
            return EIO;
        }
        return 0;
    };
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                             .source = t.from,
                                                             .names = {"a.txt", "b.txt"},
                                                             .destination = t.to},
                                                            token, {});
    CHECK(result.cancelled);
    CHECK_FALSE(result.errors.empty());
    CHECK(result.failed.empty());
}

TEST_CASE("transfer retry: move removes emptied source folders and keeps non-empty ones") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    SUBCASE("multiple subfolders via TransferQueue remove parent up to moved item only") {
        TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        fs::create_directories(from / "parent" / "Trip" / "a");
        fs::create_directories(from / "parent" / "Trip" / "b");
        fs::create_directories(to);
        std::ofstream{from / "parent" / "Trip" / "ok.txt"} << "ok";
        const fs::path lock_a = from / "parent" / "Trip" / "a" / "f1.txt";
        const fs::path lock_b = from / "parent" / "Trip" / "b" / "f2.txt";
        std::ofstream{lock_a} << "one";
        std::ofstream{lock_b} << "two";
        fs::permissions(lock_a, fs::perms::none);
        fs::permissions(lock_b, fs::perms::none);

        const TransferRequest request{.kind = TransferKind::move,
                                      .source = from,
                                      .names = {"parent/Trip"},
                                      .destination = to,
                                      .force_copy = true};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(lock_a, fs::perms::owner_all);
        fs::permissions(lock_b, fs::perms::owner_all);

        REQUIRE(first.failed.size() == 2);
        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 2);
        CHECK(retries[0].prune_to == from / "parent" / "Trip");
        CHECK(retries[1].prune_to == from / "parent" / "Trip");

        EventLoop loop;
        std::size_t finished = 0;
        TransferQueue queue{
            loop, nullptr,
            [](const Conflict& /*conflict*/, std::function<void(Resolution)> answer) {
                answer(Resolution::skip);
            },
            [&](TransferId /*id*/, const TransferRequest& /*req*/, const TransferResult& res) {
                CHECK(res.errors.empty());
                ++finished;
            }};
        for (const TransferRequest& retry : retries) {
            queue.submit(retry);
        }
        REQUIRE(run_until(loop, [&] { return finished == retries.size(); }));

        CHECK_FALSE(fs::exists(from / "parent" / "Trip"));
        CHECK(fs::exists(from / "parent"));  // outside the moved item: must stay
        CHECK(read_file(to / "Trip" / "a" / "f1.txt") == "one");
        CHECK(read_file(to / "Trip" / "b" / "f2.txt") == "two");
    }
    SUBCASE("non-empty source folder stays with its remaining files") {
        Tree t;
        const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
        std::ofstream{locked} << "secret";
        fs::permissions(locked, fs::perms::none);
        const TransferRequest request{.kind = TransferKind::move,
                                      .source = t.from,
                                      .names = {"Trip"},
                                      .destination = t.to,
                                      .force_copy = true};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(locked, fs::perms::owner_all);
        REQUIRE(first.failed.size() == 1);

        // A new file placed in the source folder before retry keeps the folder alive.
        std::ofstream{t.from / "Trip" / "deep" / "stay.txt"} << "stay";

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK(second.errors.empty());
        CHECK(read_file(t.to / "Trip" / "deep" / "locked.jpg") == "secret");
        CHECK(fs::exists(t.from / "Trip" / "deep" / "stay.txt"));
        CHECK(read_file(t.from / "Trip" / "deep" / "stay.txt") == "stay");
        CHECK_FALSE(fs::exists(locked));
    }
    SUBCASE("chained move retry still removes emptied source folders") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Tree t;
        const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
        std::ofstream{locked} << "secret";
        fs::permissions(locked, fs::perms::none);
        const TransferRequest first_req{.kind = TransferKind::move,
                                        .source = t.from,
                                        .names = {"Trip"},
                                        .destination = t.to,
                                        .force_copy = true};
        const TransferResult first = nordend::fs::run_transfer(first_req, {}, {});
        REQUIRE(first.failed.size() == 1);

        // First retry still fails (file still unreadable).
        const std::vector<TransferRequest> second_reqs =
            nordend::fs::retry_requests(first_req, first.failed);
        REQUIRE(second_reqs.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(second_reqs.front(), {}, {});
        REQUIRE(second.failed.size() == 1);
        CHECK(fs::exists(t.from / "Trip" / "deep"));

        // Second retry succeeds after fixing permissions: prune_to was preserved across retries.
        fs::permissions(locked, fs::perms::owner_all);
        const std::vector<TransferRequest> third_reqs =
            nordend::fs::retry_requests(second_reqs.front(), second.failed);
        REQUIRE(third_reqs.size() == 1);
        CHECK(third_reqs.front().prune_to == t.from / "Trip");
        const TransferResult third = nordend::fs::run_transfer(third_reqs.front(), {}, {});
        CHECK(third.errors.empty());
        CHECK(third.failed.empty());
        CHECK_FALSE(fs::exists(t.from / "Trip"));
        CHECK(fs::exists(t.from));
        CHECK(read_file(t.to / "Trip" / "deep" / "locked.jpg") == "secret");
    }
}

TEST_CASE("transfer retry: file appearing in destination asks, missing destination is refused") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Tree t;
    const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
    std::ofstream{locked} << "new";
    fs::permissions(locked, fs::perms::none);
    const TransferRequest request{
        .kind = TransferKind::copy, .source = t.from, .names = {"Trip"}, .destination = t.to};
    const TransferResult first = nordend::fs::run_transfer(request, {}, {});
    fs::permissions(locked, fs::perms::owner_all);
    REQUIRE(first.failed.size() == 1);

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 1);

    SUBCASE("existing file at destination is not replaced without asking") {
        std::ofstream{t.to / "Trip" / "deep" / "locked.jpg"} << "appeared";
        Answer skip{.resolution = Resolution::skip};
        const TransferResult second =
            nordend::fs::run_transfer(retries.front(), {}, skip.callbacks());
        CHECK(skip.asked == 1);
        CHECK(second.errors.empty());
        CHECK(read_file(t.to / "Trip" / "deep" / "locked.jpg") == "appeared");
    }
    SUBCASE("missing destination folder is refused and not created") {
        fs::remove_all(t.to / "Trip" / "deep");
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK_FALSE(second.refused.empty());
        CHECK_FALSE(fs::exists(t.to / "Trip" / "deep"));
    }
}

TEST_CASE("transfer retry: partially listed folder records whole folder without its children") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    const TempDir dir;
    const fs::path gvfs = dir.path / "gvfs";
    const fs::path share = gvfs / "sftp:host=box";
    const fs::path to = dir.path / "to";
    fs::create_directories(share / "Trip");
    fs::create_directories(to);
    std::ofstream{share / "Trip" / "a.txt"} << "a";
    const fs::path locked = share / "Trip" / "locked.txt";
    std::ofstream{locked} << "locked";
    fs::permissions(locked, fs::perms::none);

    const fs::path table = table_of(dir.path, gvfs, "fuse.gvfsd-fuse");
    nordend::fs::set_cut_listing_limits({.after = 0ms, .mount_table = table});
    const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                             .source = gvfs,
                                                             .names = {"sftp:host=box"},
                                                             .destination = to,
                                                             .mount_table = table},
                                                            {}, {});
    nordend::fs::set_cut_listing_limits({});
    fs::permissions(locked, fs::perms::owner_all);

    CHECK(std::ranges::any_of(result.errors,
                              [](const std::string& e) { return e.contains("locked.txt"); }));
    CHECK(result.failed == std::vector<PlacedItem>{{.from = share, .to = to / "sftp:host=box"}});
}

TEST_CASE("transfer retry: duplicate failures for one file appear once in failed") {
    Tree t;
    nordend::test::RenameProbe probe;
    probe.before = [](const std::string& /*from*/, const std::string& /*to*/, unsigned /*flags*/) {
        return EIO;
    };
    Answer keep{.resolution = Resolution::keep_both};
    const TransferResult dup = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                          .source = t.from,
                                                          .names = {"notes.txt", "notes.txt"},
                                                          .destination = t.to},
                                                         {}, keep.callbacks());
    CHECK(dup.errors.size() == 2);
    CHECK(dup.failed ==
          std::vector<PlacedItem>{{.from = t.from / "notes.txt", .to = t.to / "notes.txt"}});
}

TEST_CASE("transfer retry: folder that stays in destination is not pruned") {
    TempDir dir;
    const fs::path root = dir.path / "P";
    fs::create_directories(root / "Trip" / "deep");
    std::ofstream{root / "Trip" / "deep" / "x.jpg"} << "pic";

    const TransferRequest request{.kind = TransferKind::move,
                                  .source = root,
                                  .names = {"Trip", "Trip/deep/x.jpg"},
                                  .destination = root};
    TransferResult first;
    {
        nordend::test::RenameProbe probe;
        probe.before = [](const std::string& /*from*/, const std::string& /*to*/,
                          unsigned /*flags*/) { return EACCES; };
        first = nordend::fs::run_transfer(request, {}, {});
    }
    REQUIRE(first.failed == std::vector<PlacedItem>{
                                {.from = root / "Trip" / "deep" / "x.jpg", .to = root / "x.jpg"}});

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 1);
    CHECK(retries.front().prune_to.empty());

    const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
    CHECK(second.errors.empty());
    CHECK(read_file(root / "x.jpg") == "pic");
    CHECK(fs::exists(root / "Trip" / "deep"));
    CHECK(fs::exists(root / "Trip"));
}

TEST_CASE("transfer retry: lstat error in merge and unread source folder enter failed") {
    SUBCASE("lstat failure in merge group()") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Tree t;
        fs::create_directories(t.to / "Trip");
        // Readable but not searchable: names_in() lists entries, lstat() in group() fails EACCES.
        fs::permissions(t.from / "Trip", fs::perms::owner_read);
        Answer replace{.resolution = Resolution::replace};
        const TransferResult result = t.run(TransferKind::copy, {"Trip"}, replace.callbacks());
        fs::permissions(t.from / "Trip", fs::perms::owner_all);

        CHECK(result.errors.size() == 2);
        CHECK(result.failed ==
              std::vector<PlacedItem>{
                  {.from = t.from / "Trip" / "a.jpg", .to = t.to / "Trip" / "a.jpg"},
                  {.from = t.from / "Trip" / "deep", .to = t.to / "Trip" / "deep"}});
    }
    SUBCASE("lstat failure in run() group() retries photo together with its sidecar") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Tree t;
        const fs::path sub = t.from / "sub";
        fs::create_directories(sub);
        std::ofstream{sub / "P1.ORF"} << "raw";
        std::ofstream{sub / "P1.ORF.xmp"} << "xmp";
        // Readable but not searchable: names_in() succeeds, lstat() in group() fails EACCES.
        fs::permissions(sub, fs::perms::owner_read);

        const TransferRequest request{.kind = TransferKind::move,
                                      .source = t.from,
                                      .names = {"sub/P1.ORF"},
                                      .destination = t.to};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(sub, fs::perms::owner_all);

        CHECK(first.errors.size() == 1);
        REQUIRE(first.failed ==
                std::vector<PlacedItem>{{.from = sub / "P1.ORF", .to = t.to / "P1.ORF"}});
        CHECK(listing(t.to).empty());

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(t.to / "P1.ORF") == "raw");
        CHECK(read_file(t.to / "P1.ORF.xmp") == "xmp");
        CHECK_FALSE(fs::exists(sub / "P1.ORF"));
        CHECK_FALSE(fs::exists(sub / "P1.ORF.xmp"));
    }
    SUBCASE("unread source folder in run() retries photo with its sidecar and keeps new_names") {
        const TempDir dir;
        const fs::path gvfs = dir.path / "gvfs";
        const fs::path share = gvfs / "sftp:host=box";
        const fs::path to = dir.path / "to";
        fs::create_directories(share);
        fs::create_directories(to);
        std::ofstream{share / "P1.ORF"} << "raw";
        std::ofstream{share / "P1.ORF.xmp"} << "xmp";

        const fs::path table = table_of(dir.path, gvfs, "fuse.gvfsd-fuse");
        const TransferRequest request{.kind = TransferKind::copy,
                                      .source = share,
                                      .names = {"P1.ORF"},
                                      .destination = to,
                                      .mount_table = table,
                                      .new_names = {{"P1.ORF", "renamed.ORF"}}};
        nordend::fs::set_cut_listing_limits({.after = 0ms, .mount_table = table});
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        REQUIRE(first.errors.size() == 1);
        REQUIRE(first.failed ==
                std::vector<PlacedItem>{{.from = share / "P1.ORF", .to = to / "renamed.ORF"}});
        CHECK(listing(to).empty());

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        // While the listing still fails, retry keeps refusing to copy the photo without sidecars.
        const TransferResult still_unread = nordend::fs::run_transfer(retries.front(), {}, {});
        nordend::fs::set_cut_listing_limits({});
        CHECK(still_unread.errors.size() == 1);
        CHECK(still_unread.failed == first.failed);
        CHECK(listing(to).empty());

        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(to / "renamed.ORF") == "raw");
        CHECK(read_file(to / "renamed.ORF.xmp") == "xmp");
    }
}

TEST_CASE("transfer retry: symlinks replacing source folders are refused and not recorded") {
    SUBCASE("folder replaced by symlink between first run and retry") {
        if (geteuid() == 0) {
            MESSAGE("root ignores permissions: skipped");
            return;
        }
        Tree t;
        const fs::path locked = t.from / "Trip" / "deep" / "locked.jpg";
        std::ofstream{locked} << "orig";
        fs::permissions(locked, fs::perms::none);
        const TransferRequest request{.kind = TransferKind::move,
                                      .source = t.from,
                                      .names = {"Trip"},
                                      .destination = t.to,
                                      .force_copy = true};
        const TransferResult first = nordend::fs::run_transfer(request, {}, {});
        fs::permissions(locked, fs::perms::owner_all);
        REQUIRE(first.failed.size() == 1);

        const fs::path elsewhere = t.dir.path / "elsewhere";
        fs::create_directories(elsewhere / "deep");
        std::ofstream{elsewhere / "deep" / "locked.jpg"} << "other";
        fs::remove_all(t.from / "Trip");
        fs::create_directory_symlink(elsewhere, t.from / "Trip");

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK_FALSE(second.errors.empty());
        CHECK(second.failed.empty());
        CHECK(read_file(elsewhere / "deep" / "locked.jpg") == "other");
        CHECK(fs::exists(elsewhere / "deep"));
    }
    SUBCASE("folder replaced by symlink before open_folder() does not enter failed") {
        TempDir dir;
        const fs::path from = dir.path / "from";
        const fs::path to = dir.path / "to";
        const fs::path elsewhere = dir.path / "elsewhere";
        fs::create_directories(from / "a");
        fs::create_directories(from / "b");
        fs::create_directories(to);
        fs::create_directories(elsewhere);
        std::ofstream{from / "a" / "f1.txt"} << "one";
        std::ofstream{from / "b" / "f2.txt"} << "two";
        std::ofstream{elsewhere / "f2.txt"} << "trap";

        bool swapped = false;
        nordend::test::RenameProbe probe;
        probe.after = [&] {
            if (!swapped) {
                swapped = true;
                fs::remove_all(from / "b");
                fs::create_directory_symlink(elsewhere, from / "b");
            }
        };
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = from,
                                                                 .names = {"a/f1.txt", "b/f2.txt"},
                                                                 .destination = to,
                                                                 .threads = 1},
                                                                {}, {});
        CHECK(swapped);
        CHECK(result.errors.size() == 1);
        CHECK(result.failed.empty());
        CHECK(read_file(elsewhere / "f2.txt") == "trap");
    }
}

TEST_CASE("transfer retry: rclone pre-open failure enters failed and retries cleanly") {
    if (geteuid() == 0) {
        MESSAGE("root ignores permissions: skipped");
        return;
    }
    Tree t;
    const TempDir elsewhere;
    const fs::path table = rclone_table(elsewhere.path, t.to);
    fs::permissions(t.from / "notes.txt", fs::perms::none);
    const TransferRequest request = rclone_request(t, table, TransferKind::copy, {"notes.txt"});
    const TransferResult first = nordend::fs::run_transfer(request, {}, {});
    fs::permissions(t.from / "notes.txt", fs::perms::owner_all);

    REQUIRE(first.failed ==
            std::vector<PlacedItem>{{.from = t.from / "notes.txt", .to = t.to / "notes.txt"}});
    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(request, first.failed);
    REQUIRE(retries.size() == 1);
    const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
    CHECK(second.errors.empty());
    CHECK(read_file(t.to / "notes.txt") == "notes.txt");
}

TEST_CASE("transfer retry: cancel during finished clears failed without hiding errors") {
    Tree t;
    nordend::test::RenameProbe probe;
    probe.before = [](const std::string& /*from*/, const std::string& /*to*/, unsigned /*flags*/) {
        return EIO;
    };
    const CancelToken token;
    bool saw_item = false;
    const TransferResult result = nordend::fs::run_transfer(
        {.kind = TransferKind::move, .source = t.from, .names = {"notes.txt"}, .destination = t.to},
        token,
        {.progress =
             [&](const TransferProgress& progress) {
                 if (!progress.current.empty()) {
                     saw_item = true;
                 } else if (saw_item) {
                     token.cancel();
                 }
             },
         .resolve = nullptr});
    CHECK_FALSE(result.cancelled);
    CHECK(result.errors.size() == 1);
    CHECK(result.failed.empty());
}

TEST_CASE("transfer retry: vanished file is filtered out unless its drive is unmounted") {
    SUBCASE("deleted file in existing folder is filtered out in finished()") {
        Tree t;
        nordend::test::RenameProbe probe;
        probe.before = [&](const std::string& /*from*/, const std::string& /*to*/,
                           unsigned /*flags*/) {
            std::error_code ignored;
            fs::remove(t.from / "notes.txt", ignored);
            return EIO;
        };
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = t.from,
                                                                 .names = {"notes.txt"},
                                                                 .destination = t.to},
                                                                {}, {});
        CHECK(result.errors.size() == 1);
        CHECK(result.failed.empty());
    }
    SUBCASE("file on unmounted fstab drive stays on failed") {
        Tree t;
        const TempDir elsewhere;
        const fs::path fstab = elsewhere.path / "fstab";
        std::ofstream{fstab} << "//nas/photos " << t.from.string() << " cifs nofail 0 0\n";
        nordend::test::RenameProbe probe;
        probe.before = [&](const std::string& /*from*/, const std::string& /*to*/,
                           unsigned /*flags*/) {
            std::error_code ignored;
            fs::remove(t.from / "notes.txt", ignored);
            return EIO;
        };
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::move,
                                                                 .source = t.from,
                                                                 .names = {"notes.txt"},
                                                                 .destination = t.to,
                                                                 .fstab = fstab},
                                                                {}, {});
        CHECK(result.errors.size() == 1);
        CHECK(result.failed ==
              std::vector<PlacedItem>{{.from = t.from / "notes.txt", .to = t.to / "notes.txt"}});
    }
}

TEST_CASE("transfer retry: missing source on retry keeps failed until source returns") {
    SUBCASE("stat failure in by_folder() keeps list and new_names across retries") {
        Tree t;
        std::ofstream{t.to / "b.jpg"} << "existing";
        const fs::path target_file = t.from / "Trip" / "deep" / "b.jpg";
        const TransferRequest request{.kind = TransferKind::move,
                                      .source = t.from,
                                      .names = {"Trip/deep/b.jpg"},
                                      .destination = t.to};
        Answer keep{.resolution = Resolution::keep_both};
        TransferResult first;
        {
            nordend::test::RenameProbe probe;
            probe.before = [](const std::string& /*from*/, const std::string& /*to*/,
                              unsigned /*flags*/) { return EIO; };
            first = nordend::fs::run_transfer(request, {}, keep.callbacks());
        }
        REQUIRE(first.failed ==
                std::vector<PlacedItem>{{.from = target_file, .to = t.to / "b 2.jpg"}});

        const fs::path away = t.dir.path / "away";
        fs::rename(t.from, away);

        const std::vector<TransferRequest> retries =
            nordend::fs::retry_requests(request, first.failed);
        REQUIRE(retries.size() == 1);
        const TransferResult second = nordend::fs::run_transfer(retries.front(), {}, {});
        CHECK_FALSE(second.errors.empty());
        CHECK(second.failed == first.failed);

        fs::rename(away, t.from);
        const std::vector<TransferRequest> again =
            nordend::fs::retry_requests(retries.front(), second.failed);
        REQUIRE(again.size() == 1);
        Answer ask{.resolution = Resolution::skip};
        const TransferResult third = nordend::fs::run_transfer(again.front(), {}, ask.callbacks());
        CHECK(ask.asked == 0);
        CHECK(third.errors.empty());
        CHECK(third.failed.empty());
        CHECK(read_file(t.to / "b.jpg") == "existing");
        CHECK(read_file(t.to / "b 2.jpg") == "Trip/deep/b.jpg");
        CHECK_FALSE(fs::exists(target_file));
    }
    SUBCASE("invalid paths rejected by by_folder() do not enter failed") {
        Tree t;
        const TransferResult result = nordend::fs::run_transfer({.kind = TransferKind::copy,
                                                                 .source = t.from,
                                                                 .names = {"../escape", "/abs"},
                                                                 .destination = t.to},
                                                                {}, {});
        CHECK(result.errors.size() == 2);
        CHECK(result.failed.empty());
    }
}

TEST_CASE("transfer retry: retry_requests handles 10 000 move items") {
    TempDir dir;
    const fs::path from = dir.path / "from";
    const fs::path to = dir.path / "to";
    fs::create_directories(from);
    fs::create_directories(to);

    constexpr std::size_t loose = 9'999;
    TransferRequest original{
        .kind = TransferKind::move, .source = from, .names = {}, .destination = to};
    original.names.reserve(loose + 1);
    std::vector<PlacedItem> failed;
    failed.reserve(loose + 1);
    for (std::size_t i = 0; i < loose; ++i) {
        const std::string name = std::format("f{:05}.txt", i);
        original.names.push_back(name);
        failed.push_back({.from = from / name, .to = to / name});
    }
    original.names.emplace_back("Trip");
    failed.push_back(
        {.from = from / "Trip" / "deep" / "x.jpg", .to = to / "Trip" / "deep" / "x.jpg"});

    const std::vector<TransferRequest> retries = nordend::fs::retry_requests(original, failed);
    REQUIRE(retries.size() == 2);
    CHECK(retries[0].source == from);
    CHECK(retries[0].destination == to);
    CHECK(retries[0].prune_to.empty());
    CHECK(retries[0].skip_taken_sidecars);
    CHECK(retries[0].names.size() == loose);
    CHECK(retries[0].names.front() == "f00000.txt");
    CHECK(retries[0].names.back() == "f09998.txt");

    CHECK(retries[1].source == from);
    CHECK(retries[1].destination == to / "Trip" / "deep");
    CHECK(retries[1].prune_to == from / "Trip");
    CHECK(retries[1].skip_taken_sidecars);
    CHECK(retries[1].names == Names{"Trip/deep/x.jpg"});
}
