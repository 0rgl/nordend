#include "nordend/fs/probe_lanes.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/places.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::fs::ProbeLanes;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

// Runs the loop until done() holds or 5 s pass.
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

void run_for(EventLoop& loop, std::chrono::milliseconds time) {
    loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
    loop.run();
}

constexpr std::string_view kMounts =
    "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
    "40 22 0:40 / /mnt/dead rw,relatime - nfs4 host:/x rw\n"
    "41 22 0:41 / /mnt/my\\040disk rw,relatime - ext4 /dev/b rw\n";

}  // namespace

TEST_CASE("probes: every mount point, network ones too, escapes decoded") {
    const auto points = nordend::fs::every_mount_point(kMounts);
    REQUIRE(points.size() == 3);
    CHECK(points[1] == "/mnt/dead");
    CHECK(points[2] == "/mnt/my disk");
}

TEST_CASE("probes: a path goes to the longest mount point that holds it") {
    const TempDir dir;
    EventLoop loop;
    ProbeLanes lanes{loop, dir.write("mountinfo", kMounts)};
    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        "/mnt/dead",
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    int other_done = 0;
    int dead_done = 0;
    for (const char* path : {"/mnt/my disk/x", "/mnt/deadline", "trash:///"}) {
        lanes.submit(
            path, [](const CancelToken& /*token*/) { return 1; },
            [&](int /*value*/) { ++other_done; });
    }
    // "/mnt/dead/.." traverses /mnt/dead just as the kernel does, so it waits on /mnt/dead's lane.
    for (const char* path : {"/mnt/dead", "/mnt/dead/a/../b", "/mnt/dead/.."}) {
        lanes.submit(
            path, [](const CancelToken& /*token*/) { return 1; },
            [&](int /*value*/) { ++dead_done; });
    }
    REQUIRE(run_until(loop, [&] { return other_done == 3; }));
    CHECK(dead_done == 0);

    gate.set_value();
    REQUIRE(run_until(loop, [&] { return dead_done == 3; }));
}

TEST_CASE("probes: a stuck mount holds only its own looks, and going away waits for none") {
    const TempDir dir;
    EventLoop loop;
    auto lanes = std::make_unique<ProbeLanes>(loop, dir.write("mountinfo", kMounts));
    std::promise<void> answer;
    const std::shared_future<void> answered = answer.get_future().share();
    bool stuck_done = false;
    bool local_done = false;
    lanes->submit(
        "/mnt/dead/photos",
        [answered](const CancelToken& /*token*/) {
            answered.wait();  // a server that stopped answering
            return 1;
        },
        [&](int /*value*/) { stuck_done = true; });
    lanes->submit(
        "/home/u", [](const CancelToken& /*token*/) { return 2; },
        [&](int /*value*/) { local_done = true; });
    REQUIRE(run_until(loop, [&] { return local_done; }));
    CHECK_FALSE(stuck_done);

    const auto before = std::chrono::steady_clock::now();
    lanes.reset();  // the stuck look is left behind
    CHECK(std::chrono::steady_clock::now() - before < 1s);
    answer.set_value();
    run_for(loop, 50ms);
    CHECK_FALSE(stuck_done);  // nothing delivered once the lanes are gone
}

TEST_CASE("probes: looks on one mount come back in order, a cancelled one not at all") {
    EventLoop loop;
    ProbeLanes lanes{loop};
    std::vector<int> got;
    for (int i = 0; i < 5; ++i) {
        const CancelToken token = lanes.submit(
            "/", [i](const CancelToken& /*token*/) { return i; },
            [&](int value) { got.push_back(value); });
        if (i == 2) {
            token.cancel();
        }
    }
    REQUIRE(run_until(loop, [&] { return got.size() == 4; }));
    CHECK(got == std::vector<int>{0, 1, 3, 4});
}

TEST_CASE("probes: a link to another mount is followed by name only, its look goes there") {
    const TempDir dir;
    std::filesystem::create_directory(dir.path / "real");
    std::filesystem::create_directory_symlink("/mnt/dead/photos", dir.path / "NAS");  // ~/NAS
    std::filesystem::create_directory_symlink("real", dir.path / "here");
    const std::vector<std::filesystem::path> mounts{"/mnt/my disk", "/mnt/dead"};
    const auto leaves = [&](const std::filesystem::path& path,
                            const std::filesystem::path& point) -> std::filesystem::path {
        const auto found = ProbeLanes::leaves_mount(ProbeLanes::start(path, point), point, mounts);
        return found ? found->done / found->rest : std::filesystem::path{};
    };
    CHECK(leaves(dir.path / "NAS" / "2026", "/") == "/mnt/dead/photos/2026");
    CHECK(leaves(dir.path / "here" / "x", "/").empty());
    CHECK(leaves(dir.path / "missing" / "x", "/").empty());
    CHECK(leaves("trash:///", "/").empty());
    // On a mount below "/", the folders down to it are not taken for another mount's.
    CHECK(leaves("/mnt/dead/x", "/mnt/dead").empty());
    CHECK(leaves("/mnt/dead", "/mnt/dead").empty());
    // Handed over at a name that is a link, the next lane reads it before going on.
    const auto handed =
        ProbeLanes::leaves_mount({.done = dir.path / "NAS", .rest = "2026"}, "/", mounts);
    CHECK((handed ? handed->done / handed->rest : std::filesystem::path{}) ==
          "/mnt/dead/photos/2026");

    // The look through the link waits on the dead share's thread, not on the home disk's.
    EventLoop loop;
    auto lanes = std::make_unique<ProbeLanes>(loop, dir.write("mountinfo", kMounts));
    std::promise<void> answer;
    const std::shared_future<void> answered = answer.get_future().share();
    bool stuck_done = false;
    bool local_done = false;
    lanes->submit(
        dir.path / "NAS",
        [answered](const CancelToken& /*token*/) {
            answered.wait();
            return 1;
        },
        [&](int /*value*/) { stuck_done = true; });
    lanes->submit(
        dir.path / "here", [](const CancelToken& /*token*/) { return 2; },
        [&](int /*value*/) { local_done = true; });
    REQUIRE(run_until(loop, [&] { return local_done; }));
    CHECK_FALSE(stuck_done);
    answer.set_value();
    REQUIRE(run_until(loop, [&] { return stuck_done; }));
}

TEST_CASE("probes: remote_program resolves multi-component paths with relative symlinks and ..") {
    const TempDir dir;
    const std::filesystem::path local = dir.path / "local";
    const std::filesystem::path dead = dir.path / "dead";
    std::filesystem::create_directories(local / "a" / "b");
    std::filesystem::create_directories(local / "a" / "sub");
    std::filesystem::create_directories(local / "a" / "bin");
    std::filesystem::create_directories(dead / "sub");
    // Relative symlink staying on the local mount, followed by "..".
    std::filesystem::create_directory_symlink("../sub", local / "a" / "b" / "rel_local");
    // Relative symlink climbing out with ".." onto the remote nfs4 mount.
    std::filesystem::create_directory_symlink("../../../dead", local / "a" / "b" / "rel_remote");

    const std::filesystem::path mountinfo =
        dir.write("mountinfo",
                  "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                  "40 22 0:40 / " +
                      dead.string() + " rw,relatime - nfs4 host:/x rw\n");
    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};

    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool local_prog_done = false;
    bool remote_prog_done = false;
    bool control_done = false;
    // Multi-component local program with relative symlink and "..": stays on local lane.
    lanes.submit(
        local, local / "a" / "b" / "rel_local" / ".." / "bin" / "tool",
        [](const CancelToken& /*token*/) { return 1; },
        [&](int /*value*/) { local_prog_done = true; });
    // Multi-component program reaching nfs4 through relative symlink and "..": moves to dead lane.
    lanes.submit(
        local, local / "a" / "b" / "rel_remote" / "sub" / ".." / "tool",
        [](const CancelToken& /*token*/) { return 2; },
        [&](int /*value*/) { remote_prog_done = true; });
    lanes.submit(
        local, [](const CancelToken& /*token*/) { return 3; },
        [&](int /*value*/) { control_done = true; });

    REQUIRE(run_until(loop, [&] { return local_prog_done && control_done; }));
    CHECK_FALSE(remote_prog_done);

    gate.set_value();
    REQUIRE(run_until(loop, [&] { return remote_prog_done; }));
}

TEST_CASE("probes: removable media and autofs programs move off fixed local directory lanes") {
    const TempDir dir;
    const std::filesystem::path home = dir.path / "home";
    const std::filesystem::path elsewhere = dir.path / "elsewhere";
    const std::filesystem::path autofs_point = dir.path / "autofs_nas";
    std::filesystem::create_directories(home);
    std::filesystem::create_directories(elsewhere);
    std::filesystem::create_directories(autofs_point);
    // A symlink inside the autofs mount back to "/": if the directory lane ever walked inside the
    // autofs mount instead of stopping at its boundary, it would follow this link back to "/".
    std::filesystem::create_directory_symlink(elsewhere, autofs_point / "bin");

    const std::filesystem::path mountinfo =
        dir.write("mountinfo",
                  "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                  "25 22 0:25 / " +
                      home.string() +
                      " rw,relatime - btrfs /dev/h rw\n"
                      "50 22 0:50 / /run/media/u/USB rw,relatime - ext4 /dev/sdu rw\n"
                      "60 22 0:60 / " +
                      autofs_point.string() + " rw,relatime - autofs systemd-1 rw\n");
    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};

    std::promise<void> usb_gate;
    std::promise<void> autofs_gate;
    const std::shared_future<void> usb_ready = usb_gate.get_future().share();
    const std::shared_future<void> autofs_ready = autofs_gate.get_future().share();
    lanes.submit(
        "/run/media/u/USB",
        [usb_ready](const CancelToken& /*token*/) {
            usb_ready.wait();
            return 0;
        },
        [](int /*value*/) {});
    lanes.submit(
        autofs_point / "hold",
        [autofs_ready](const CancelToken& /*token*/) {
            autofs_ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool usb_prog_done = false;
    bool autofs_from_root_done = false;
    bool autofs_from_home_done = false;
    bool root_control_done = false;
    bool home_control_done = false;
    lanes.submit(
        dir.path, "/run/media/u/USB/bin/tool", [](const CancelToken& /*token*/) { return 1; },
        [&](int /*value*/) { usb_prog_done = true; });
    lanes.submit(
        dir.path, autofs_point / "bin" / "tool", [](const CancelToken& /*token*/) { return 2; },
        [&](int /*value*/) { autofs_from_root_done = true; });
    lanes.submit(
        home, autofs_point / "bin" / "tool", [](const CancelToken& /*token*/) { return 3; },
        [&](int /*value*/) { autofs_from_home_done = true; });
    lanes.submit(
        dir.path, [](const CancelToken& /*token*/) { return 4; },
        [&](int /*value*/) { root_control_done = true; });
    lanes.submit(
        home, [](const CancelToken& /*token*/) { return 5; },
        [&](int /*value*/) { home_control_done = true; });

    REQUIRE(run_until(loop, [&] { return root_control_done && home_control_done; }));
    CHECK_FALSE(usb_prog_done);
    CHECK_FALSE(autofs_from_root_done);
    CHECK_FALSE(autofs_from_home_done);

    usb_gate.set_value();
    autofs_gate.set_value();
    REQUIRE(run_until(
        loop, [&] { return usb_prog_done && autofs_from_root_done && autofs_from_home_done; }));
}

TEST_CASE("a dead gvfs share does not hold looks at another share") {
    const TempDir dir;
    EventLoop loop;
    ProbeLanes lanes{
        loop, dir.write("mountinfo",
                        "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                        "40 22 0:40 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n")};
    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    bool healthy = false;
    lanes.submit(
        "/run/user/1000/gvfs/sftp:host=dead/a",
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});
    lanes.submit(
        "/run/user/1000/gvfs/sftp:host=alive/a", [](const CancelToken& /*token*/) { return 1; },
        [&](int /*value*/) { healthy = true; });
    CHECK(run_until(loop, [&] { return healthy; }));
    gate.set_value();
    run_until(loop, [&] { return healthy; });
}

TEST_CASE("probes: kio-fuse shares isolate, cross-share symlinks forward, and idle lanes expire") {
    const TempDir dir;
    const std::filesystem::path gvfs = dir.path / "gvfs";
    const std::filesystem::path share_a = gvfs / "sftp:host=a";
    const std::filesystem::path share_b = gvfs / "sftp:host=b";
    const std::filesystem::path kio = dir.path / "kio";
    std::filesystem::create_directories(share_a);
    std::filesystem::create_directories(share_b / "target");
    std::filesystem::create_directories(kio / "smb");
    std::filesystem::create_directories(kio / "sftp");
    std::filesystem::create_directory_symlink("../sftp:host=b/target", share_a / "to_b");
    std::filesystem::create_directory_symlink(share_b / "target", share_a / "to_b_abs");

    const std::filesystem::path mountinfo =
        dir.write("mountinfo",
                  "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                  "40 22 0:40 / " +
                      gvfs.string() +
                      " rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
                      "41 22 0:41 / " +
                      kio.string() + " rw - fuse.kio-fuse kio-fuse rw\n");
    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo, std::chrono::milliseconds{40}};

    // Separate kio-fuse top-level entries do not block each other.
    std::promise<void> kio_gate;
    const std::shared_future<void> kio_ready = kio_gate.get_future().share();
    bool kio_other_done = false;
    lanes.submit(
        kio / "smb" / "dead",
        [kio_ready](const CancelToken& /*token*/) {
            kio_ready.wait();
            return 0;
        },
        [](int /*value*/) {});
    lanes.submit(
        kio / "sftp" / "alive", [](const CancelToken& /*token*/) { return 1; },
        [&](int /*value*/) { kio_other_done = true; });
    REQUIRE(run_until(loop, [&] { return kio_other_done; }));
    kio_gate.set_value();

    // Symlinks from share A to share B (relative and absolute) run on share B's lane, not share
    // A's.
    std::promise<void> b_gate;
    const std::shared_future<void> b_ready = b_gate.get_future().share();
    std::thread::id b_tid{};
    std::thread::id rel_tid{};
    std::thread::id abs_tid{};
    bool a_done = false;
    bool rel_done = false;
    bool abs_done = false;

    lanes.submit(
        share_b / "target",
        [b_ready](const CancelToken& /*token*/) {
            b_ready.wait();
            return std::this_thread::get_id();
        },
        [&](std::thread::id tid) { b_tid = tid; });
    lanes.submit(
        share_a / "to_b", [](const CancelToken& /*token*/) { return std::this_thread::get_id(); },
        [&](std::thread::id tid) {
            rel_tid = tid;
            rel_done = true;
        });
    lanes.submit(
        share_a / "to_b_abs",
        [](const CancelToken& /*token*/) { return std::this_thread::get_id(); },
        [&](std::thread::id tid) {
            abs_tid = tid;
            abs_done = true;
        });
    lanes.submit(
        share_a, [](const CancelToken& /*token*/) { return 1; }, [&](int /*v*/) { a_done = true; });

    REQUIRE(run_until(loop, [&] { return a_done; }));
    CHECK_FALSE(rel_done);
    CHECK_FALSE(abs_done);

    b_gate.set_value();
    REQUIRE(run_until(loop, [&] { return rel_done && abs_done; }));
    CHECK(rel_tid == b_tid);
    CHECK(abs_tid == b_tid);

    // Idle per-share threads exit and drop their lanes.
    REQUIRE(run_until(loop, [&] { return lanes.lane_count() == 0; }));
}
