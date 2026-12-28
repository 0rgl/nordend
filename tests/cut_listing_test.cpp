#include <algorithm>
#include <chrono>
#include <cstddef>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <unistd.h>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/batch_rename.hpp"
#include "nordend/fs/compress.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/transfer.hpp"
#include "temp_dir.hpp"

using nordend::fs::cut_listing;
using nordend::fs::TransferKind;
using nordend::fs::TransferResult;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

// A folder that stands in for a gvfs share. Every listing counts as slow until answer().
struct Share {
    TempDir dir;
    fs::path gvfs = dir.path / "gvfs";
    fs::path share;
    fs::path to = dir.path / "to";
    fs::path table = dir.path / "mountinfo";

    explicit Share(std::string_view name = "sftp:host=box") : share{gvfs / name} {
        fs::create_directories(share / "Trip" / "Sub");
        fs::create_directories(to);
        std::ofstream{share / "Trip" / "a.txt"} << "a";
        std::ofstream{share / "Trip" / "Sub" / "b.txt"} << "b";
        struct stat info{};
        REQUIRE(::stat(gvfs.c_str(), &info) == 0);
        std::ofstream{table} << std::format("1 0 {}:{} / {} rw - fuse.gvfsd-fuse gvfsd-fuse rw\n",
                                            major(info.st_dev), minor(info.st_dev),
                                            fs::canonical(gvfs).string());
        nordend::fs::set_cut_listing_limits({.after = 0ms, .mount_table = table});
    }

    ~Share() { nordend::fs::set_cut_listing_limits({}); }

    Share(const Share&) = delete;
    Share& operator=(const Share&) = delete;
    Share(Share&&) = delete;
    Share& operator=(Share&&) = delete;

    void answer() const { nordend::fs::set_cut_listing_limits({.mount_table = table}); }

    [[nodiscard]] TransferResult copy(const fs::path& from, const std::string& name) const {
        return nordend::fs::run_transfer(
            {.source = from, .names = {name}, .destination = to, .mount_table = table}, {},
            {.progress = nullptr,
             .resolve = [](const nordend::fs::Conflict& conflict) {  // folders are merged
                 return conflict.directory ? nordend::fs::Resolution::replace
                                           : nordend::fs::Resolution::skip;
             }});
    }
};

std::size_t naming(const std::vector<std::string>& errors, std::string_view folder) {
    return static_cast<std::size_t>(std::ranges::count_if(errors, [&](const std::string& error) {
        return error.starts_with(std::format("{}: ", folder));
    }));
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

TEST_CASE("cut listing: a first read of 55 s or more, only on a gvfs network share") {
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [name, share] : std::vector<std::pair<std::string_view, bool>>{
             {"sftp:host=box", true},
             {"smb-share:server=nas,share=docs", true},
             {"mtp:host=Phone", false},
             {"sftp", false},
         }) {
        CAPTURE(name);
        const Share at{name};
        at.answer();
        const fs::path trip = at.share / "Trip";
        const int fd = ::open(trip.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        CHECK_FALSE(cut_listing(now - 50s, trip));
        CHECK_FALSE(cut_listing(now - 50s, fd));
        CHECK((cut_listing(now - 55s, trip) == std::errc::timed_out) == share);
        CHECK((cut_listing(now - 55s, fd) == std::errc::timed_out) == share);
        ::close(fd);
        CHECK_FALSE(cut_listing(now - 1h, at.to));
    }
}

TEST_CASE("cut listing: the view keeps the files that came and warns until it is read again") {
    const Share at;
    nordend::core::EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    nordend::fs::DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load(), 10ms};
    const auto loaded = [&model] { return !model.loading(); };

    model.open(at.share / "Trip");
    REQUIRE(run_until(loop, loaded));
    CHECK_FALSE(model.error());
    CHECK(model.listing().entries().size() == 2);
    CHECK_FALSE(model.problem().empty());

    at.answer();
    model.reload();
    REQUIRE(run_until(loop, loaded));
    CHECK(model.listing().entries().size() == 2);
    CHECK(model.problem().empty());
}

TEST_CASE("cut listing: a copy keeps what came and names each folder") {
    const Share at;
    const std::string name = at.share.filename().string();
    const fs::path copied = at.to / name / "Trip";
    // From the folder above the share, which is not on it: only the folders copied are cut.
    const TransferResult part = at.copy(at.gvfs, name);
    CHECK(part.errors.size() == 3);
    CHECK(naming(part.errors, name) == 1);
    CHECK(naming(part.errors, name + "/Trip") == 1);
    CHECK(naming(part.errors, name + "/Trip/Sub") == 1);
    CHECK(fs::exists(copied / "a.txt"));
    CHECK(fs::exists(copied / "Sub" / "b.txt"));

    std::ofstream{at.share / "Trip" / "new.txt"} << "new";
    CHECK(naming(at.copy(at.gvfs, name).errors, name) == 1);  // merged into the first copy
    CHECK(fs::exists(copied / "a.txt"));

    at.answer();
    CHECK(at.copy(at.gvfs, name).errors.empty());
    CHECK(fs::exists(copied / "new.txt"));
}

TEST_CASE("cut listing: nothing is copied when the items' own folder is cut") {
    const Share at;  // sidecars may be missing
    CHECK(at.copy(at.share, "Trip").errors.size() == 1);
    CHECK_FALSE(fs::exists(at.to / "Trip"));
    at.answer();
    CHECK(at.copy(at.share, "Trip").errors.empty());
    CHECK(fs::exists(at.to / "Trip" / "Sub" / "b.txt"));
}

TEST_CASE("cut listing: an archive and a rename say so") {
    const Share at;
    const TransferResult packed = nordend::fs::run_compress({.kind = TransferKind::compress,
                                                             .source = at.share,
                                                             .names = {"Trip"},
                                                             .destination = at.to,
                                                             .mount_table = at.table,
                                                             .archive_name = "Trip.zip"},
                                                            {}, {});
    CHECK(naming(packed.errors, "Trip") == 1);
    CHECK(naming(packed.errors, "Trip/Sub") == 1);

    const std::vector<nordend::fs::NameChange> changes{{.from = "a.txt", .to = "c.txt"}};
    CHECK_FALSE(nordend::fs::rename_batch(at.share / "Trip", changes, at.table).problem.empty());
    CHECK(fs::exists(at.share / "Trip" / "a.txt"));
    at.answer();
    CHECK(nordend::fs::rename_batch(at.share / "Trip", changes, at.table).problem.empty());
    CHECK(fs::exists(at.share / "Trip" / "c.txt"));
}
