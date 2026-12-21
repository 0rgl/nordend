#include "nordend/core/file_watcher.hpp"

#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/resource.h>
#include <system_error>
#include <unistd.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::FileWatcher;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

// Runs the loop for a fixed time: long enough for inotify and the settle timer.
void run_for(EventLoop& loop, std::chrono::milliseconds time) {
    loop.add_timer(time, 0ms, [&loop] { loop.quit(0); });
    loop.run();
}

// The process's inotify instances, as /proc/self/fd shows them.
int inotify_instances() {
    int count = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator{"/proc/self/fd", error}) {
        std::error_code ignored;
        if (std::filesystem::read_symlink(entry.path(), ignored).string() == "anon_inode:inotify") {
            ++count;
        }
    }
    return count;
}

// While it lives, no new descriptor can be opened (RLIMIT_NOFILE at the lowest free one), so
// inotify_init1 fails with EMFILE, as when the user's inotify instances are all taken.
class NoDescriptorsLeft {
public:
    NoDescriptorsLeft() {
        REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved_) == 0);
        const int lowest = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        REQUIRE(lowest >= 0);
        ::close(lowest);
        rlimit tight = saved_;
        tight.rlim_cur = static_cast<rlim_t>(lowest);
        REQUIRE(::setrlimit(RLIMIT_NOFILE, &tight) == 0);
    }

    ~NoDescriptorsLeft() { ::setrlimit(RLIMIT_NOFILE, &saved_); }

    NoDescriptorsLeft(const NoDescriptorsLeft&) = delete;
    NoDescriptorsLeft& operator=(const NoDescriptorsLeft&) = delete;
    NoDescriptorsLeft(NoDescriptorsLeft&&) = delete;
    NoDescriptorsLeft& operator=(NoDescriptorsLeft&&) = delete;

private:
    rlimit saved_{};
};

}  // namespace

TEST_CASE("file watcher: write, other files, coalescing, rename, removal") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "colors.toml";
    EventLoop loop;
    int calls = 0;
    const FileWatcher watcher{loop, file, [&] { ++calls; }, 20ms};

    SUBCASE("several writes in a row are one change") {
        for (int i = 0; i < 5; ++i) {
            dir.write("colors.toml", "x");
        }
        run_for(loop, 150ms);
        CHECK(calls == 1);
    }
    SUBCASE("other files in the directory are ignored") {
        dir.write("config.toml", "x");
        dir.write("colors.toml.tmp", "x");
        run_for(loop, 150ms);
        CHECK(calls == 0);
    }
    SUBCASE("an atomic replacement by rename is seen") {
        const std::filesystem::path temp = dir.write("colors.toml.tmp", "x");
        run_for(loop, 100ms);
        std::filesystem::rename(temp, file);
        run_for(loop, 150ms);
        CHECK(calls == 1);
    }
    SUBCASE("removal is seen, and later changes still are") {
        dir.write("colors.toml", "x");
        run_for(loop, 150ms);
        std::filesystem::remove(file);
        run_for(loop, 150ms);
        dir.write("colors.toml", "y");
        run_for(loop, 150ms);
        CHECK(calls == 3);
    }
}

TEST_CASE("file watcher creates a missing directory") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "nordend" / "colors.toml";
    EventLoop loop;
    int calls = 0;
    const FileWatcher watcher{loop, file, [&] { ++calls; }, 20ms};
    CHECK(std::filesystem::is_directory(file.parent_path()));
    std::ofstream{file} << "x";
    run_for(loop, 150ms);
    CHECK(calls == 1);
}

TEST_CASE("file watcher: another program's directory is never created") {
    const TempDir dir;
    const std::filesystem::path file = dir.path / "gtk-4.0" / "gtk.css";
    EventLoop loop;
    CHECK_THROWS_AS(
        FileWatcher(loop, file, [] {}, 20ms, FileWatcher::Directory::existing), std::system_error);
    CHECK_FALSE(std::filesystem::exists(file.parent_path()));
}

TEST_CASE("file watchers of one loop share one inotify instance (#57)") {
    const TempDir dir;
    const int before = inotify_instances();
    EventLoop loop;
    int colors = 0;
    int config = 0;
    int other = 0;
    // Two files in one folder, one in another: one instance, two watches.
    const FileWatcher colors_watcher{loop, dir.path / "colors.toml", [&] { ++colors; }, 20ms};
    auto config_watcher =
        std::make_unique<FileWatcher>(loop, dir.path / "config.toml", [&] { ++config; }, 20ms);
    const FileWatcher other_watcher{loop, dir.path / "gtk" / "gtk.css", [&] { ++other; }, 20ms};
    CHECK(inotify_instances() == before + 1);

    // Each sees only its own file.
    dir.write("colors.toml", "x");
    run_for(loop, 150ms);
    CHECK(colors == 1);
    CHECK(config == 0);
    CHECK(other == 0);
    dir.write("config.toml", "x");
    dir.write("gtk/gtk.css", "x");
    run_for(loop, 150ms);
    CHECK(colors == 1);
    CHECK(config == 1);
    CHECK(other == 1);

    // One watcher gone, the other in its folder still hears its file.
    config_watcher.reset();
    dir.write("colors.toml", "y");
    dir.write("config.toml", "y");
    run_for(loop, 150ms);
    CHECK(colors == 2);
    CHECK(config == 1);

    // Another loop gets an instance of its own.
    {
        EventLoop second;
        const FileWatcher elsewhere{second, dir.path / "colors.toml", [] {}, 20ms};
        CHECK(inotify_instances() == before + 2);
    }
    CHECK(inotify_instances() == before + 1);
}

TEST_CASE("file watchers: the instance goes with the loop's last watcher") {
    const TempDir dir;
    const int before = inotify_instances();
    EventLoop loop;
    {
        const FileWatcher one{loop, dir.path / "a.toml", [] {}, 20ms};
        const FileWatcher two{loop, dir.path / "b.toml", [] {}, 20ms};
        CHECK(inotify_instances() == before + 1);
    }
    CHECK(inotify_instances() == before);
    int calls = 0;
    const FileWatcher again{loop, dir.path / "a.toml", [&] { ++calls; }, 20ms};
    CHECK(inotify_instances() == before + 1);
    dir.write("a.toml", "x");
    run_for(loop, 150ms);
    CHECK(calls == 1);
}

TEST_CASE("file watchers: one that joins a watched folder hears only what comes after it") {
    const TempDir dir;
    EventLoop loop;
    int first = 0;
    const FileWatcher watcher{loop, dir.path / "colors.toml", [&] { ++first; }, 20ms};
    dir.write("colors.toml", "x");  // queued, not read yet: the loop has not run
    int second = 0;
    const FileWatcher joined{loop, dir.path / "colors.toml", [&] { ++second; }, 20ms};
    run_for(loop, 150ms);
    CHECK(first == 1);
    CHECK(second == 0);
    dir.write("colors.toml", "y");
    run_for(loop, 150ms);
    CHECK(first == 2);
    CHECK(second == 1);
}

TEST_CASE("file watchers: a folder that goes lets its watch go, and a new one works") {
    const TempDir dir;
    EventLoop loop;
    std::filesystem::create_directories(dir.path / "gone");
    int calls = 0;
    {
        const FileWatcher watcher{loop, dir.path / "gone" / "a.toml", [] {}, 20ms};
        std::filesystem::remove_all(dir.path / "gone");
        run_for(loop, 100ms);  // IN_IGNORED read
    }
    const FileWatcher fresh{loop, dir.path / "b.toml", [&] { ++calls; }, 20ms};
    dir.write("b.toml", "x");
    run_for(loop, 150ms);
    CHECK(calls == 1);
}

// Not under the sanitizers: their runtimes need descriptors of their own (ASan's pipe() to probe
// memory), and with none left they stop the whole run.
TEST_CASE("watchers: with no inotify instance left, they are made and stay quiet (#57)" *
          doctest::skip(kSanitized)) {
    const TempDir dir;
    std::filesystem::create_directories(dir.path / "gtk-4.0");
    std::filesystem::create_directories(dir.path / "folder");
    dir.write("photos.zip", "PK");
    EventLoop loop;  // its own descriptors first
    int calls = 0;
    std::unique_ptr<FileWatcher> file;
    std::unique_ptr<FileWatcher> existing;
    std::unique_ptr<nordend::fs::DirectoryWatcher> folders;
    std::error_code on_folder;
    std::error_code on_archive;
    std::error_code on_missing;
    bool missing_throws = false;
    bool following = true;
    {
        const NoDescriptorsLeft full;
        file =
            std::make_unique<FileWatcher>(loop, dir.path / "colors.toml", [&] { ++calls; }, 20ms);
        existing = std::make_unique<FileWatcher>(
            loop, dir.path / "gtk-4.0" / "gtk.css", [&] { ++calls; }, 20ms,
            FileWatcher::Directory::existing);
        try {
            const FileWatcher missing{loop, dir.path / "gtk-3.0" / "gtk.css", [] {}, 20ms,
                                      FileWatcher::Directory::existing};
        } catch (const std::system_error&) {
            missing_throws = true;
        }
        folders = std::make_unique<nordend::fs::DirectoryWatcher>(loop);
        following = folders->following();
        const auto none = [](const auto& /*events*/) {};
        folders->watch(dir.path / "folder", none, [&](std::error_code e) { on_folder = e; });
        folders->watch(dir.path / "photos.zip", none, [&](std::error_code e) { on_archive = e; });
        folders->watch(dir.path / "gone", none, [&](std::error_code e) { on_missing = e; });
    }
    run_for(loop, 100ms);
    CHECK_FALSE(following);
    // A folder that must exist and does not is still refused, as with a watch.
    CHECK(missing_throws);
    // What the kernel would have said about the path, then that nothing follows a folder: an
    // archive still opens as a folder (ENOTDIR), a missing one is an error.
    CHECK(on_folder == std::errc::too_many_files_open);
    CHECK(on_archive == std::errc::not_a_directory);
    CHECK(on_missing == std::errc::no_such_file_or_directory);
    // Quiet.
    dir.write("colors.toml", "x");
    dir.write("gtk-4.0/gtk.css", "x");
    run_for(loop, 100ms);
    CHECK(calls == 0);
    // An instance free again: the next watch takes it, and follows.
    std::error_code again = std::make_error_code(std::errc::interrupted);
    int events = 0;
    const auto id = folders->watch(
        dir.path / "folder", [&](const auto& /*events*/) { ++events; },
        [&](std::error_code e) { again = e; });
    CHECK(folders->following());
    run_for(loop, 50ms);
    CHECK_FALSE(again);
    dir.write("folder/new.txt", "x");
    run_for(loop, 100ms);
    CHECK(events > 0);
    folders->unwatch(id);
}

TEST_CASE("file watcher: watches config.toml and settings.toml together") {
    const TempDir dir;
    EventLoop loop;
    int calls = 0;
    const FileWatcher watcher{loop, dir.path,
                              std::vector<std::string>{"config.toml", "settings.toml"},
                              [&] { ++calls; }, 20ms};

    // Creating settings.toml fires once.
    dir.write("settings.toml", "[sidebar]\ntree = true\n");
    run_for(loop, 150ms);
    CHECK(calls == 1);

    // Atomic replacement of settings.toml fires once.
    const std::filesystem::path tmp = dir.write(".settings.toml.tmp", "[sidebar]\ntree = false\n");
    run_for(loop, 80ms);
    std::filesystem::rename(tmp, dir.path / "settings.toml");
    run_for(loop, 150ms);
    CHECK(calls == 2);

    // Simultaneous edits to both files coalesce into a single callback.
    dir.write("config.toml", "[font]\nsize = 14\n");
    dir.write("settings.toml", "[font]\nsize = 16\n");
    run_for(loop, 150ms);
    CHECK(calls == 3);

    // Removing settings.toml fires once; unrelated files are ignored.
    std::filesystem::remove(dir.path / "settings.toml");
    run_for(loop, 150ms);
    CHECK(calls == 4);

    dir.write("other.toml", "x = 1\n");
    run_for(loop, 150ms);
    CHECK(calls == 4);
}

TEST_CASE("file watcher: empty name list creates no watch and no directory") {
    const TempDir dir;
    const int before = inotify_instances();
    EventLoop loop;
    const std::filesystem::path absent = dir.path / "never_created";
    {
        const FileWatcher empty_list{loop, absent, std::vector<std::string>{}, [] {}, 20ms};
        const FileWatcher blank_name{loop, absent, std::vector<std::string>{""}, [] {}, 20ms};
        CHECK_FALSE(std::filesystem::exists(absent));
        CHECK(inotify_instances() == before);
    }
}

TEST_CASE("file watcher: settle is measured from the last event (lazy re-arm)") {
    const TempDir dir;
    EventLoop loop;
    int calls = 0;
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point fired{};
    const FileWatcher watcher{loop, dir.path / "settings.toml",
                              [&] {
                                  ++calls;
                                  fired = std::chrono::steady_clock::now();
                              },
                              60ms};

    dir.write("settings.toml", "a = 1\n");
    loop.add_timer(35ms, 0ms, [&] { dir.write("settings.toml", "a = 2\n"); });
    run_for(loop, 220ms);
    CHECK(calls == 1);
    CHECK(fired - start >= 90ms);
}

TEST_CASE("config watcher: follows symlink targets in other directories and updates on reload") {
    namespace fs = std::filesystem;
    const TempDir dir;
    fs::create_directories(dir.path / "cfg");
    fs::create_directories(dir.path / "dots1");
    fs::create_directories(dir.path / "dots2");

    const fs::path target1 = dir.write("dots1/settings.toml", "[sidebar]\ntree = true\n");
    const fs::path target2 = dir.write("dots2/settings.toml", "[sidebar]\ntree = false\n");
    const fs::path cfg_file = dir.write("cfg/config.toml", "[font]\nsize = 14\n");
    const fs::path ovl_link = dir.path / "cfg" / "settings.toml";
    fs::create_symlink("../dots1/settings.toml", ovl_link);

    EventLoop loop;
    int calls = 0;
    const nordend::core::ConfigWatcher watcher{loop, cfg_file, [&] { ++calls; }, 20ms};

    // Editing the symlink target directly in another directory triggers a reload.
    dir.write("dots1/settings.toml", "[sidebar]\ntree = false\n");
    run_for(loop, 150ms);
    CHECK(calls == 1);

    // Retargeting the symlink to another directory refreshes target watches after reload.
    fs::remove(ovl_link);
    fs::create_symlink("../dots2/settings.toml", ovl_link);
    run_for(loop, 150ms);
    CHECK(calls == 2);

    // Now edits to dots2/settings.toml trigger reloads, while dots1 no longer does.
    dir.write("dots1/settings.toml", "[sidebar]\ntree = true\n");
    run_for(loop, 150ms);
    CHECK(calls == 2);

    dir.write("dots2/settings.toml", "[sidebar]\ntree = true\n");
    run_for(loop, 150ms);
    CHECK(calls == 3);
    static_cast<void>(target1);
    static_cast<void>(target2);
}

TEST_CASE(
    "config watcher: recovers symlink target watch after directory removal and self-destroy") {
    namespace fs = std::filesystem;
    const TempDir dir;
    fs::create_directories(dir.path / "cfg");
    fs::create_directories(dir.path / "dots");
    dir.write("dots/settings.toml", "[sidebar]\ntree = true\n");
    const fs::path cfg_file = dir.write("cfg/config.toml", "[font]\nsize = 14\n");
    const fs::path ovl_link = dir.path / "cfg" / "settings.toml";
    fs::create_symlink("../dots/settings.toml", ovl_link);

    EventLoop loop;
    int calls = 0;
    auto watcher =
        std::make_unique<nordend::core::ConfigWatcher>(loop, cfg_file, [&] { ++calls; }, 20ms);

    // Removing the target directory drops its watch (IN_IGNORED, watch_ = -1).
    fs::remove_all(dir.path / "dots");
    run_for(loop, 100ms);

    // Recreating the target directory and triggering a reload re-establishes the target watch.
    fs::create_directories(dir.path / "dots");
    dir.write("dots/settings.toml", "[sidebar]\ntree = false\n");
    dir.write("cfg/config.toml", "[font]\nsize = 15\n");
    run_for(loop, 150ms);
    const int after_reload = calls;
    CHECK(after_reload >= 1);

    dir.write("dots/settings.toml", "[sidebar]\ntree = true\n");
    run_for(loop, 150ms);
    CHECK(calls == after_reload + 1);

    // Destroying ConfigWatcher inside its own callback must be safe (no use-after-free).
    watcher.reset();
    int destroyed_calls = 0;
    watcher = std::make_unique<nordend::core::ConfigWatcher>(
        loop, cfg_file,
        [&] {
            ++destroyed_calls;
            watcher.reset();
        },
        20ms);
    dir.write("cfg/config.toml", "[font]\nsize = 16\n");
    run_for(loop, 150ms);
    CHECK(destroyed_calls == 1);
    CHECK(watcher == nullptr);
}
