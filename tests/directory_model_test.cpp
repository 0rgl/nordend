#include "nordend/fs/directory_model.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/operations.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::DirectoryModel;
using nordend::fs::DirectoryWatcher;
using nordend::fs::Entry;
using nordend::fs::ModelChange;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

// Runs the loop until done() holds (checked after every iteration's timer) or 5 s pass.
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

std::vector<std::string> names(const DirectoryModel& model) {
    std::vector<std::string> out;
    for (const Entry& entry : model.listing().entries()) {
        out.push_back(entry.name);
    }
    return out;
}

const Entry* find(const DirectoryModel& model, std::string_view name) {
    const auto& entries = model.listing().entries();
    const auto it = std::ranges::find(entries, name, &Entry::name);
    return it == entries.end() ? nullptr : &*it;
}

// A model on a temporary directory, with every change recorded.
struct Fixture {
    TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 2};
    DirectoryWatcher watcher{loop};
    DirectoryModel model{loop, pool, watcher, nordend::fs::MimeDatabase::load(), 10ms};
    std::vector<ModelChange> changes;
    bool loaded = false;

    Fixture() {
        model.set_change_handler([this](const ModelChange& change) {
            changes.push_back(change);
            loaded = loaded || change.loaded;
        });
    }

    void open() {
        model.open(dir.path);
        REQUIRE(run_until(loop, [this] { return loaded; }));
        changes.clear();
    }

    // Waits until the listing satisfies done, then a little longer to catch extra notifications.
    void settle(const std::function<bool()>& done) {
        REQUIRE(run_until(loop, done));
        run_for(loop, 40ms);
    }

    [[nodiscard]] std::vector<std::string> all(
        std::vector<std::string> ModelChange::* field) const {
        std::vector<std::string> out;
        for (const ModelChange& change : changes) {
            out.insert(out.end(), (change.*field).begin(), (change.*field).end());
        }
        std::ranges::sort(out);
        return out;
    }
};

}  // namespace

TEST_CASE("model: initial load, sorted, then loaded") {
    Fixture f;
    f.dir.write("b.txt", "b");
    f.dir.write("a10.txt", "a");
    f.dir.write("a9.txt", "a");
    std::filesystem::create_directory(f.dir.path / "sub");
    f.model.open(f.dir.path);
    CHECK(f.model.loading());
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    CHECK_FALSE(f.model.loading());
    CHECK_FALSE(f.model.error());
    CHECK(f.changes.front().reset);
    CHECK(names(f.model) == std::vector<std::string>{"sub", "a9.txt", "a10.txt", "b.txt"});
    CHECK(f.model.listing().entries().front().mime == nordend::fs::MimeDatabase::kDirectory);
}

TEST_CASE("model: create, write, delete, mkdir") {
    Fixture f;
    f.dir.write("keep.txt", "1");
    f.open();

    f.dir.write("new.txt", "hello");
    std::filesystem::create_directory(f.dir.path / "folder");
    f.settle([&] { return find(f.model, "new.txt") != nullptr && find(f.model, "folder"); });
    CHECK(f.all(&ModelChange::added) == std::vector<std::string>{"folder", "new.txt"});
    CHECK(find(f.model, "new.txt")->size == 5);
    CHECK(find(f.model, "folder")->is_directory());

    f.changes.clear();
    f.dir.write("keep.txt", "now longer");
    f.settle([&] {
        const Entry* keep = find(f.model, "keep.txt");
        return keep != nullptr && keep->size == 10;
    });
    CHECK(f.all(&ModelChange::updated) == std::vector<std::string>{"keep.txt"});
    CHECK(f.all(&ModelChange::added).empty());

    f.changes.clear();
    std::filesystem::remove(f.dir.path / "new.txt");
    f.settle([&] { return find(f.model, "new.txt") == nullptr; });
    CHECK(f.all(&ModelChange::removed) == std::vector<std::string>{"new.txt"});
    CHECK(names(f.model) == std::vector<std::string>{"folder", "keep.txt"});
}

TEST_CASE("model: a hidden entry left out is still known when it changes or goes") {
    Fixture f;
    f.dir.write(".hidden", "1");
    f.model.set_filter(false, {});
    f.open();

    f.dir.write(".hidden", "longer");
    f.settle([&] { return !f.changes.empty() && f.model.listing().hidden().front().size == 6; });
    CHECK(f.all(&ModelChange::updated) == std::vector<std::string>{".hidden"});
    CHECK(f.all(&ModelChange::added).empty());

    f.changes.clear();
    std::filesystem::remove(f.dir.path / ".hidden");
    f.settle([&] { return f.model.listing().hidden().empty(); });
    CHECK(f.all(&ModelChange::removed) == std::vector<std::string>{".hidden"});
}

TEST_CASE("model: renames inside the directory, and moves in and out") {
    Fixture f;
    f.dir.write("old.txt", "x");
    std::filesystem::create_directory(f.dir.path / "elsewhere");
    f.open();

    std::filesystem::rename(f.dir.path / "old.txt", f.dir.path / "new.txt");
    f.settle([&] { return find(f.model, "new.txt") != nullptr; });
    REQUIRE(f.changes.size() == 1);
    REQUIRE(f.changes[0].renamed.size() == 1);
    CHECK(f.changes[0].renamed[0] == std::pair<std::string, std::string>{"old.txt", "new.txt"});
    CHECK(f.changes[0].added.empty());
    CHECK(f.changes[0].removed.empty());
    CHECK(find(f.model, "old.txt") == nullptr);

    // Out of the watched directory: a removal. Back in: an addition.
    f.changes.clear();
    std::filesystem::rename(f.dir.path / "new.txt", f.dir.path / "elsewhere" / "moved.txt");
    f.settle([&] { return find(f.model, "new.txt") == nullptr; });
    CHECK(f.all(&ModelChange::removed) == std::vector<std::string>{"new.txt"});
    f.changes.clear();
    std::filesystem::rename(f.dir.path / "elsewhere" / "moved.txt", f.dir.path / "back.txt");
    f.settle([&] { return find(f.model, "back.txt") != nullptr; });
    CHECK(f.all(&ModelChange::added) == std::vector<std::string>{"back.txt"});
}

TEST_CASE("model: a change of case leaves one entry, also where case does not count") {
    Fixture f;
    f.dir.write("P1.JPG", "x");
    f.open();
    REQUIRE_FALSE(nordend::fs::rename_entry(f.dir.path, "P1.JPG", "P1.jpg").error);
    f.settle([&] { return find(f.model, "P1.jpg") != nullptr; });
    CHECK(names(f.model) == std::vector<std::string>{"P1.jpg"});
    REQUIRE(f.changes.size() == 1);
    CHECK(f.changes[0].renamed ==
          std::vector<std::pair<std::string, std::string>>{{"P1.JPG", "P1.jpg"}});

    // Back and forth before the listing is read again.
    f.changes.clear();
    REQUIRE_FALSE(nordend::fs::rename_entry(f.dir.path, "P1.jpg", "P1.JPG").error);
    REQUIRE_FALSE(nordend::fs::rename_entry(f.dir.path, "P1.JPG", "P1.jpg").error);
    REQUIRE_FALSE(nordend::fs::rename_entry(f.dir.path, "P1.jpg", "P1.JPG").error);
    f.settle([&] { return find(f.model, "P1.JPG") != nullptr; });
    CHECK(names(f.model) == std::vector<std::string>{"P1.JPG"});
}

TEST_CASE("model: a rename through a name between is one rename") {
    Fixture f;
    f.dir.write("a.txt", "x");
    f.open();
    std::filesystem::rename(f.dir.path / "a.txt", f.dir.path / ".between");
    std::filesystem::rename(f.dir.path / ".between", f.dir.path / "b.txt");
    f.settle([&] { return find(f.model, "b.txt") != nullptr; });
    REQUIRE(f.changes.size() == 1);
    CHECK(f.changes[0].renamed ==
          std::vector<std::pair<std::string, std::string>>{{"a.txt", "b.txt"}});
    CHECK(f.changes[0].added.empty());
    CHECK(f.changes[0].removed.empty());

    // One name between used twice: two renames.
    f.dir.write("e.txt", "e");
    f.settle([&] { return find(f.model, "e.txt") != nullptr; });
    f.changes.clear();
    std::filesystem::rename(f.dir.path / "b.txt", f.dir.path / ".between");
    std::filesystem::rename(f.dir.path / ".between", f.dir.path / "b2.txt");
    std::filesystem::rename(f.dir.path / "e.txt", f.dir.path / ".between");
    std::filesystem::rename(f.dir.path / ".between", f.dir.path / "e2.txt");
    f.settle([&] { return find(f.model, "e2.txt") != nullptr; });
    REQUIRE(f.changes.size() == 1);
    std::vector<std::pair<std::string, std::string>> renamed = f.changes[0].renamed;
    std::ranges::sort(renamed);
    CHECK(renamed == std::vector<std::pair<std::string, std::string>>{{"b.txt", "b2.txt"},
                                                                      {"e.txt", "e2.txt"}});
    std::filesystem::rename(f.dir.path / "b2.txt", f.dir.path / "b.txt");
    f.settle([&] { return find(f.model, "b.txt") != nullptr; });

    // Deleted on the way: what goes on is another file.
    f.changes.clear();
    std::filesystem::rename(f.dir.path / "b.txt", f.dir.path / ".between");
    std::filesystem::remove(f.dir.path / ".between");
    f.dir.write(".between", "y");
    std::filesystem::rename(f.dir.path / ".between", f.dir.path / "c.txt");
    f.settle(
        [&] { return find(f.model, "c.txt") != nullptr && find(f.model, "b.txt") == nullptr; });
    CHECK(std::ranges::all_of(f.changes, [](const ModelChange& c) { return c.renamed.empty(); }));
    CHECK(f.all(&ModelChange::removed) == std::vector<std::string>{"b.txt"});
    CHECK(f.all(&ModelChange::added) == std::vector<std::string>{"c.txt"});

    // Two names swapped at once (mv --exchange): both stay.
    f.dir.write("d.txt", "d");
    f.settle([&] { return find(f.model, "d.txt") != nullptr; });
    f.changes.clear();
    if (renameat2(AT_FDCWD, (f.dir.path / "c.txt").c_str(), AT_FDCWD,
                  (f.dir.path / "d.txt").c_str(), RENAME_EXCHANGE) == 0) {
        f.settle([&] { return !f.changes.empty(); });
        CHECK(names(f.model) == std::vector<std::string>{"c.txt", "d.txt", "e2.txt"});
        CHECK(f.all(&ModelChange::removed).empty());
    }
}

TEST_CASE("model: a burst of 500 files arrives in a few notifications") {
    Fixture f;
    f.open();
    for (int i = 0; i < 500; ++i) {
        f.dir.write("f" + std::to_string(i), "");
    }
    f.settle([&] { return f.model.listing().entries().size() == 500; });
    CHECK(f.all(&ModelChange::added).size() == 500);
    CHECK(f.changes.size() < 20);
    MESSAGE("500 files in " << f.changes.size() << " notifications");
}

TEST_CASE("model: changes during the load are neither lost nor doubled") {
    Fixture f;
    for (int i = 0; i < 300; ++i) {
        f.dir.write("f" + std::to_string(i), "");
    }
    f.model.open(f.dir.path);  // watching and loading
    f.dir.write("during.txt", "");
    std::filesystem::remove(f.dir.path / "f0");
    f.settle([&] { return f.loaded && find(f.model, "during.txt") && !find(f.model, "f0"); });
    CHECK(f.model.listing().entries().size() == 300);
    std::vector<std::string> sorted = names(f.model);
    std::ranges::sort(sorted);
    CHECK(std::ranges::adjacent_find(sorted) == sorted.end());  // no duplicates
}

TEST_CASE("model: the directory is deleted, or cannot be opened") {
    Fixture f;
    const std::filesystem::path sub = f.dir.path / "sub";
    std::filesystem::create_directory(sub);
    f.dir.write("sub/a", "");
    f.model.open(sub);
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    std::filesystem::remove_all(sub);
    f.settle([&] { return static_cast<bool>(f.model.error()); });
    CHECK(f.model.error() == std::errc::no_such_file_or_directory);
    CHECK(f.model.listing().entries().empty());

    f.model.open(f.dir.path / "absent");
    CHECK(f.model.loading());  // the path is looked at off the loop thread
    REQUIRE(run_until(f.loop, [&] { return static_cast<bool>(f.model.error()); }));
    CHECK(f.model.error() == std::errc::no_such_file_or_directory);
    CHECK_FALSE(f.model.loading());
}

TEST_CASE("watcher: a watch dropped before it is in place says nothing, and keeps the folder's") {
    const TempDir dir;
    EventLoop loop;
    DirectoryWatcher watcher{loop};
    bool first_ready = false;
    int first_events = 0;
    const auto first = watcher.watch(
        dir.path, [&](const auto& /*events*/) { ++first_events; },
        [&](std::error_code /*error*/) { first_ready = true; });
    REQUIRE(run_until(loop, [&] { return first_ready; }));

    // A second watch on the folder shares the first's kernel watch: dropping the first while the
    // second is on its way must not remove it.
    std::error_code second_error = std::make_error_code(std::errc::interrupted);
    int second_events = 0;
    const auto second = watcher.watch(
        dir.path, [&](const auto& /*events*/) { ++second_events; },
        [&](std::error_code error) { second_error = error; });
    watcher.unwatch(first);
    bool third_ready = false;
    const auto third = watcher.watch(
        dir.path, [](const auto& /*events*/) {},
        [&](std::error_code /*error*/) { third_ready = true; });
    watcher.unwatch(third);
    run_for(loop, 50ms);
    CHECK_FALSE(third_ready);
    CHECK_FALSE(second_error);

    dir.write("x", "");
    REQUIRE(run_until(loop, [&] { return second_events > 0; }));
    CHECK(first_events == 0);
    watcher.unwatch(second);
}

TEST_CASE("model: two models on one directory share the watch") {
    Fixture f;
    DirectoryModel second{f.loop, f.pool, f.watcher, nullptr, 10ms};
    bool second_loaded = false;
    second.set_change_handler([&](const ModelChange& c) { second_loaded |= c.loaded; });
    f.open();
    second.open(f.dir.path);
    REQUIRE(run_until(f.loop, [&] { return second_loaded; }));

    f.dir.write("x", "");
    f.settle([&] { return find(f.model, "x") && find(second, "x"); });

    second.open(f.dir.path / "absent");  // drops its watch; the first must keep working
    f.dir.write("y", "");
    f.settle([&] { return find(f.model, "y") != nullptr; });
}

TEST_CASE("model: destroying a model after its watcher does not touch the watcher") {
    const TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::shared_ptr<DirectoryModel> model;
    {
        DirectoryWatcher watcher{loop};
        model = std::make_shared<DirectoryModel>(loop, pool, watcher, nullptr, 10ms);
        bool loaded = false;
        model->set_change_handler([&](const ModelChange& c) { loaded |= c.loaded; });
        model->open(dir.path);
        REQUIRE(run_until(loop, [&] { return loaded; }));
        // Post a callback holding the model so ~EventLoop() would also drop it cleanly.
        loop.post([kept = model] { (void)kept; });
    }
    // watcher is destroyed here; destroying model now must not use-after-free watcher.
    model.reset();
}

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

// Tightens RLIMIT_NOFILE to the lowest free fd so inotify_init1 fails with EMFILE.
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

// Counts kernel inotify watches held by this process via /proc/self/fdinfo.
std::size_t kernel_inotify_watches() {
    std::size_t watches = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator{"/proc/self/fd", error}) {
        std::error_code ignored;
        if (std::filesystem::read_symlink(entry.path(), ignored).string() != "anon_inode:inotify") {
            continue;
        }
        std::ifstream info{"/proc/self/fdinfo/" + entry.path().filename().string()};
        std::string line;
        while (std::getline(info, line)) {
            if (line.starts_with("inotify wd:")) {
                ++watches;
            }
        }
    }
    return watches;
}

bool has_no_duplicates(const nordend::fs::Listing& listing) {
    std::unordered_set<std::string_view> seen;
    seen.reserve(listing.entries().size() + listing.hidden().size());
    for (const Entry& entry : listing.entries()) {
        if (!seen.insert(entry.name).second) {
            return false;
        }
    }
    for (const Entry& entry : listing.hidden()) {
        if (!seen.insert(entry.name).second) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST_CASE("model: preload adopts live changes made before model open") {
    const TempDir other;
    Fixture f;
    f.dir.write("keep.txt", "1");
    f.dir.write("gone.txt", "bye");
    f.dir.write("mod.txt", "a");

    const std::size_t watches_before = kernel_inotify_watches();
    const auto mime = nordend::fs::MimeDatabase::load();
    DirectoryModel::preload(f.pool, f.watcher, f.dir.path, {.mime = mime});

    // Mutate the directory before the model exists (create, modify, delete).
    f.dir.write("added.txt", "hello");
    f.dir.write("mod.txt", "much longer");
    std::filesystem::remove(f.dir.path / "gone.txt");

    f.model.open(f.dir.path);
    REQUIRE(run_until(f.loop, [&] {
        const Entry* mod = find(f.model, "mod.txt");
        return f.loaded && find(f.model, "added.txt") != nullptr &&
               find(f.model, "gone.txt") == nullptr && mod != nullptr && mod->size == 11;
    }));
    CHECK_FALSE(f.model.loading());
    CHECK_FALSE(f.model.error());
    CHECK(has_no_duplicates(f.model.listing()));
    CHECK(std::ranges::is_sorted(f.model.listing().entries(), f.model.listing().order()));
    CHECK(names(f.model) == std::vector<std::string>{"added.txt", "keep.txt", "mod.txt"});

    // Leaving f.dir.path must drop its only watch: if open() had not adopted the preload, the
    // orphaned preload watch would stay alive until drop_preload().
    f.loaded = false;
    f.model.open(other.path);
    REQUIRE(run_until(f.loop, [&] { return f.loaded && f.model.watching(); }));
    bool drained = false;
    static_cast<void>(f.watcher.probe(
        f.dir.path, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));
    CHECK(kernel_inotify_watches() == watches_before + 1);
}

TEST_CASE("model: preload adopts changes made after watch is armed before open") {
    Fixture f;
    f.dir.write("initial.txt", "1");
    f.dir.write("removed.txt", "x");
    f.dir.write("edited.txt", "1");

    const auto mime = nordend::fs::MimeDatabase::load();
    DirectoryModel::preload(f.pool, f.watcher, f.dir.path, {.mime = mime});

    // A second watch on the same mount runs strictly after the preload's inotify_add_watch and
    // confirms when inotify has already delivered the events into the watcher before open().
    bool probe_ready = false;
    bool saw_created = false;
    bool saw_removed = false;
    bool saw_edited = false;
    const auto probe_watch = f.watcher.watch(
        f.dir.path,
        [&](const std::vector<nordend::fs::DirectoryEvent>& events) {
            for (const auto& ev : events) {
                if (ev.name == "created.txt") {
                    saw_created = true;
                } else if (ev.name == "removed.txt") {
                    saw_removed = true;
                } else if (ev.name == "edited.txt") {
                    saw_edited = true;
                }
            }
        },
        [&](std::error_code error) {
            REQUIRE_FALSE(error);
            probe_ready = true;
        });
    REQUIRE(run_until(f.loop, [&] { return probe_ready; }));

    f.dir.write("created.txt", "new");
    f.dir.write("edited.txt", "updated");
    std::filesystem::remove(f.dir.path / "removed.txt");
    REQUIRE(run_until(f.loop, [&] { return saw_created && saw_removed && saw_edited; }));
    f.watcher.unwatch(probe_watch);

    f.model.open(f.dir.path);
    REQUIRE(run_until(f.loop, [&] {
        const Entry* edited = find(f.model, "edited.txt");
        return f.loaded && find(f.model, "created.txt") != nullptr &&
               find(f.model, "removed.txt") == nullptr && edited != nullptr && edited->size == 7;
    }));
    CHECK_FALSE(f.model.loading());
    CHECK(has_no_duplicates(f.model.listing()));
    CHECK(std::ranges::is_sorted(f.model.listing().entries(), f.model.listing().order()));
    CHECK(names(f.model) == std::vector<std::string>{"created.txt", "edited.txt", "initial.txt"});
}

TEST_CASE("model: opening another folder cancels an unfinished load and unused preload") {
    Fixture f;
    const TempDir other;
    for (int i = 0; i < 600; ++i) {
        f.dir.write("old_" + std::to_string(i), "x");
    }
    other.write("alpha.txt", "a");
    other.write("beta.txt", "b");

    // Unused preload for f.dir.path, followed by opening other.path and dropping preload.
    const std::size_t watches_before = kernel_inotify_watches();
    DirectoryModel::preload(f.pool, f.watcher, f.dir.path, {});
    f.model.open(other.path);
    f.watcher.drop_preload();
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    // Barrier on the same mount guarantees the dropped preload's watch cleanup has finished.
    bool drained = false;
    static_cast<void>(f.watcher.probe(
        f.dir.path, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));
    CHECK(kernel_inotify_watches() == watches_before + 1);
    CHECK(f.model.path() == other.path);
    CHECK(names(f.model) == std::vector<std::string>{"alpha.txt", "beta.txt"});

    // Start loading a large directory, then immediately switch before it finishes.
    f.loaded = false;
    f.model.open(f.dir.path);
    f.model.open(other.path);
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    CHECK(f.model.path() == other.path);
    CHECK(names(f.model) == std::vector<std::string>{"alpha.txt", "beta.txt"});
    CHECK(has_no_duplicates(f.model.listing()));
}

TEST_CASE("model: changing sort, filter, and hidden mid-load stays sorted and duplicate-free") {
    Fixture f;
    for (int i = 0; i < 1200; ++i) {
        f.dir.write("file_" + std::to_string(i) + ".txt",
                    std::string(static_cast<std::size_t>(i % 17), 'x'));
    }
    for (int i = 0; i < 40; ++i) {
        f.dir.write(".dot_" + std::to_string(i), "h");
    }

    const auto mime = nordend::fs::MimeDatabase::load();
    DirectoryModel::preload(
        f.pool, f.watcher, f.dir.path, {.first_chunk = 64, .max_chunk = 128, .mime = mime},
        nordend::fs::SortOrder{.key = nordend::fs::SortKey::name, .mime = mime.get()});

    int step = 0;
    bool order_valid = true;
    bool unique_valid = true;
    f.model.set_change_handler([&](const ModelChange& change) {
        f.changes.push_back(change);
        f.loaded = f.loaded || change.loaded;
        if (!std::ranges::is_sorted(f.model.listing().entries(), f.model.listing().order())) {
            order_valid = false;
        }
        if (!has_no_duplicates(f.model.listing())) {
            unique_valid = false;
        }
        if (!change.added.empty()) {
            ++step;
            if (step == 1) {
                f.model.set_order(
                    {.key = nordend::fs::SortKey::size, .descending = true, .mime = mime.get()});
            } else if (step == 2) {
                f.model.set_filter(false, {});
            } else if (step == 3) {
                f.model.set_only(
                    [](const Entry& entry) { return entry.name.starts_with("file_1"); });
            }
        }
    });

    f.model.open(f.dir.path);
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    // Apply any remaining state transitions if all entries arrived in fewer chunks.
    if (step < 1) {
        f.model.set_order(
            {.key = nordend::fs::SortKey::size, .descending = true, .mime = mime.get()});
    }
    if (step < 2) {
        f.model.set_filter(false, {});
    }
    if (step < 3) {
        f.model.set_only([](const Entry& entry) { return entry.name.starts_with("file_1"); });
    }

    CHECK(order_valid);
    CHECK(unique_valid);
    CHECK(std::ranges::is_sorted(f.model.listing().entries(), f.model.listing().order()));
    CHECK(has_no_duplicates(f.model.listing()));
    // 1 ("file_1.txt") + 10 ("file_10".."file_19") + 100 ("file_100".."file_199") +
    // 200 ("file_1000".."file_1199") = 311 matching entries, zero dotfiles.
    CHECK(f.model.listing().entries().size() == 311);
    CHECK(f.model.listing().hidden().size() == 929);
}

TEST_CASE("model: preloading missing and unreadable directories reports errors cleanly") {
    Fixture f;
    const std::filesystem::path missing = f.dir.path / "does_not_exist";
    DirectoryModel::preload(f.pool, f.watcher, missing, {});
    f.model.open(missing);
    REQUIRE(run_until(f.loop, [&] { return static_cast<bool>(f.model.error()); }));
    CHECK(f.model.error() == std::errc::no_such_file_or_directory);
    CHECK_FALSE(f.model.loading());
    CHECK(f.model.listing().entries().empty());

    if (geteuid() != 0) {
        const std::filesystem::path locked = f.dir.path / "locked";
        std::filesystem::create_directory(locked);
        REQUIRE(chmod(locked.c_str(), 0000) == 0);

        struct RestoreMode {
            std::filesystem::path path;

            explicit RestoreMode(std::filesystem::path p) : path{std::move(p)} {}

            ~RestoreMode() { static_cast<void>(chmod(path.c_str(), 0700)); }

            RestoreMode(const RestoreMode&) = delete;
            RestoreMode& operator=(const RestoreMode&) = delete;
            RestoreMode(RestoreMode&&) = delete;
            RestoreMode& operator=(RestoreMode&&) = delete;
        } const restore{locked};

        f.loaded = false;
        DirectoryModel::preload(f.pool, f.watcher, locked, {});
        f.model.open(locked);
        REQUIRE(run_until(f.loop, [&] { return static_cast<bool>(f.model.error()); }));
        CHECK(f.model.error() == std::errc::permission_denied);
        CHECK_FALSE(f.model.loading());
        CHECK(f.model.listing().entries().empty());
    }
}

TEST_CASE("model: closing mid-load and mid-preload is safe") {
    const TempDir dir;
    for (int i = 0; i < 1500; ++i) {
        dir.write("item_" + std::to_string(i), "data");
    }

    // Destroy watcher and pool while a preload is still in flight.
    {
        EventLoop loop;
        WorkerPool pool{loop, 4};
        DirectoryWatcher watcher{loop};
        DirectoryModel::preload(pool, watcher, dir.path,
                                {.first_chunk = 64, .max_chunk = 128, .share_after = 128});
    }

    // Destroy model while a direct open is actively loading chunks (tab close), then keep running
    // the loop so any in-flight worker delivery lands after model destruction.
    {
        EventLoop loop;
        WorkerPool pool{loop, 4};
        DirectoryWatcher watcher{loop};
        auto model = std::make_unique<DirectoryModel>(loop, pool, watcher, nullptr, 10ms);
        model->open(dir.path);
        model.reset();
        bool worker_done = false;
        static_cast<void>(pool.submit(
            nordend::core::Priority::prefetch,
            [](const nordend::core::CancelToken&) { return true; },
            [&](bool) { worker_done = true; }));
        REQUIRE(run_until(loop, [&] { return worker_done; }));
    }
}

TEST_CASE("model: inotify queue overflow triggers a full reload") {
    Fixture f;
    const std::filesystem::path a = f.dir.write("a.txt", "a");
    const std::filesystem::path b = f.dir.write("b.txt", "b");
    f.open();

    std::size_t max_queued = 16384;
    if (std::ifstream proc{"/proc/sys/fs/inotify/max_queued_events"}; proc) {
        std::size_t value = 0;
        if (proc >> value && value > 0) {
            max_queued = value;
        }
    }
    if (max_queued > 131072) {
        return;  // avoid excessive syscalls on systems with huge custom kernel limits
    }

    const int fd_a = ::open(a.c_str(), O_RDONLY | O_CLOEXEC);
    const int fd_b = ::open(b.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd_a >= 0);
    REQUIRE(fd_b >= 0);

    struct CloseGuard {
        int a;
        int b;

        CloseGuard(int first, int second) : a{first}, b{second} {}

        ~CloseGuard() {
            ::close(a);
            ::close(b);
        }

        CloseGuard(const CloseGuard&) = delete;
        CloseGuard& operator=(const CloseGuard&) = delete;
        CloseGuard(CloseGuard&&) = delete;
        CloseGuard& operator=(CloseGuard&&) = delete;
    } const close_fds{fd_a, fd_b};

    // Alternating fchmod on two distinct files prevents kernel event coalescing and fills the
    // inotify queue until IN_Q_OVERFLOW is queued.
    for (std::size_t i = 0; i < (max_queued / 2) + 64; ++i) {
        const mode_t mode = (i % 2 == 0) ? 0600 : 0644;
        static_cast<void>(::fchmod(fd_a, mode));
        static_cast<void>(::fchmod(fd_b, mode));
    }
    f.dir.write("after_overflow.txt", "ok");

    bool saw_reset = false;
    bool reloaded = false;
    f.model.set_change_handler([&](const ModelChange& change) {
        saw_reset = saw_reset || change.reset;
        if (saw_reset && change.loaded) {
            reloaded = true;
        }
    });
    REQUIRE(run_until(f.loop, [&] { return reloaded; }));
    CHECK(saw_reset);
    CHECK(find(f.model, "after_overflow.txt") != nullptr);
    CHECK(has_no_duplicates(f.model.listing()));
}

TEST_CASE("model: without inotify capacity, directories still load without live updates" *
          doctest::skip(kSanitized)) {
    const TempDir dir;
    dir.write("alpha.txt", "a");
    dir.write("beta.txt", "b");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::unique_ptr<DirectoryWatcher> watcher;
    std::unique_ptr<DirectoryModel> model;
    bool loaded = false;
    {
        const NoDescriptorsLeft full;
        watcher = std::make_unique<DirectoryWatcher>(loop);
        model = std::make_unique<DirectoryModel>(loop, pool, *watcher, nullptr, 10ms);
        model->set_change_handler([&](const ModelChange& change) { loaded |= change.loaded; });
        DirectoryModel::preload(pool, *watcher, dir.path, {});
        model->open(dir.path);
    }
    CHECK_FALSE(watcher->following());
    REQUIRE(run_until(loop, [&] { return loaded; }));
    CHECK_FALSE(model->error());
    CHECK_FALSE(model->loading());
    CHECK(names(*model) == std::vector<std::string>{"alpha.txt", "beta.txt"});
}

TEST_CASE("model: stale events while another mount is stuck do not poison a new watch") {
    Fixture f;
    const std::filesystem::path old_dir = f.dir.path / "before";
    const std::filesystem::path new_dir = f.dir.path / "after";
    std::filesystem::create_directory(old_dir);
    f.dir.write("before/inside.txt", "ok");

    // Hold a separate mount's probe lane (/proc) so a pending watch stays in pending_ throughout.
    auto lane_entered = std::make_shared<std::promise<void>>();
    auto release_lane = std::make_shared<std::promise<void>>();
    const std::shared_future<void> gate = release_lane->get_future().share();

    struct ReleaseGuard {
        std::shared_ptr<std::promise<void>> promise;

        explicit ReleaseGuard(std::shared_ptr<std::promise<void>> p) : promise{std::move(p)} {}

        ~ReleaseGuard() {
            if (promise) {
                promise->set_value();
            }
        }

        ReleaseGuard(const ReleaseGuard&) = delete;
        ReleaseGuard& operator=(const ReleaseGuard&) = delete;
        ReleaseGuard(ReleaseGuard&&) = delete;
        ReleaseGuard& operator=(ReleaseGuard&&) = delete;
    } const release_guard{release_lane};

    static_cast<void>(f.watcher.probe(
        "/proc",
        [lane_entered, gate](const nordend::core::CancelToken&) {
            lane_entered->set_value();
            gate.wait();
            return 0;
        },
        [](int) {}));
    lane_entered->get_future().wait();
    const auto stuck = f.watcher.watch("/proc", [](const auto&) {});

    // Open old_dir in model A and keep a second watch on the same inode so its kernel wd stays
    // alive after model A unwatches on directory_gone.
    f.model.open(old_dir);
    REQUIRE(run_until(f.loop, [&] { return f.loaded; }));
    bool holder_ready = false;
    bool holder_saw_gone = false;
    const auto holder = f.watcher.watch(
        old_dir,
        [&](const std::vector<nordend::fs::DirectoryEvent>& events) {
            for (const auto& ev : events) {
                if (ev.kind == nordend::fs::DirectoryEvent::Kind::directory_gone) {
                    holder_saw_gone = true;
                }
            }
        },
        [&](std::error_code error) {
            REQUIRE_FALSE(error);
            holder_ready = true;
        });
    REQUIRE(run_until(f.loop, [&] { return holder_ready; }));

    // Rename old_dir -> new_dir: IN_MOVE_SELF arrives while `stuck` keeps pending_ non-empty.
    std::filesystem::rename(old_dir, new_dir);
    REQUIRE(
        run_until(f.loop, [&] { return static_cast<bool>(f.model.error()) && holder_saw_gone; }));

    // Opening the renamed folder reuses the held wd and must not inherit the stale directory_gone.
    DirectoryModel reopened{f.loop, f.pool, f.watcher, nullptr, 10ms};
    bool reopened_loaded = false;
    reopened.set_change_handler(
        [&](const ModelChange& change) { reopened_loaded |= change.loaded; });
    reopened.open(new_dir);
    REQUIRE(
        run_until(f.loop, [&] { return reopened_loaded || static_cast<bool>(reopened.error()); }));
    CHECK_FALSE(reopened.error());
    CHECK(reopened_loaded);
    CHECK(names(reopened) == std::vector<std::string>{"inside.txt"});

    f.watcher.unwatch(holder);
    f.watcher.unwatch(stuck);
}

TEST_CASE("model: early directory_gone on shared wd reloads renamed folder and fails if deleted") {
    Fixture f;
    const std::filesystem::path base = std::filesystem::canonical(f.dir.path);
    const std::filesystem::path old_dir = base / "before";
    const std::filesystem::path new_dir = base / "after";
    std::filesystem::create_directory(old_dir);
    f.dir.write("before/inside.txt", "ok");

    // Hold a watch on old_dir so its kernel wd stays alive across the rename.
    bool holder_ready = false;
    const auto holder = f.watcher.watch(
        old_dir, [](const std::vector<nordend::fs::DirectoryEvent>&) {},
        [&](std::error_code error) {
            REQUIRE_FALSE(error);
            holder_ready = true;
        });
    REQUIRE(run_until(f.loop, [&] { return holder_ready; }));

    // Rename old_dir -> new_dir and immediately open new_dir without spinning the loop in between.
    // Re-adding on early directory_gone triggers a second reset via overflow; wait for that final
    // reload to settle instead of stopping on the first loaded notification.
    const std::vector<std::string> expected{"inside.txt"};
    std::filesystem::rename(old_dir, new_dir);
    f.model.open(new_dir);
    REQUIRE(run_until(f.loop, [&] {
        const auto resets =
            std::ranges::count_if(f.changes, [](const ModelChange& c) { return c.reset; });
        return static_cast<bool>(f.model.error()) ||
               (resets >= 2 && !f.model.loading() && names(f.model) == expected);
    }));
    CHECK_FALSE(f.model.error());
    CHECK_FALSE(f.model.loading());
    CHECK(names(f.model) == expected);
    f.watcher.unwatch(holder);

    // If the directory is deleted after inotify_add_watch and before added(), re-adding fails.
    const std::filesystem::path doomed = base / "doomed";
    std::filesystem::create_directory(doomed);
    f.dir.write("doomed/file.txt", "x");
    bool doomed_holder_ready = false;
    const auto doomed_holder = f.watcher.watch(
        doomed, [](const std::vector<nordend::fs::DirectoryEvent>&) {},
        [&](std::error_code error) {
            REQUIRE_FALSE(error);
            doomed_holder_ready = true;
        });
    REQUIRE(run_until(f.loop, [&] { return doomed_holder_ready; }));

    DirectoryModel deleted_model{f.loop, f.pool, f.watcher, nullptr, 10ms};
    deleted_model.open(doomed);
    auto removed = std::make_shared<std::promise<void>>();
    static_cast<void>(f.watcher.probe(
        doomed,
        [doomed, removed](const nordend::core::CancelToken&) {
            std::filesystem::remove_all(doomed);
            removed->set_value();
            return 0;
        },
        [](int) {}));
    removed->get_future().wait();

    REQUIRE(run_until(f.loop, [&] { return static_cast<bool>(deleted_model.error()); }));
    CHECK(deleted_model.error() == std::errc::no_such_file_or_directory);
    CHECK_FALSE(deleted_model.loading());
    CHECK(deleted_model.listing().entries().empty());
    f.watcher.unwatch(doomed_holder);
}

TEST_CASE("model: reopening the same folder without spinning the loop loads once") {
    Fixture f;
    for (int i = 0; i < 64; ++i) {
        f.dir.write("f_" + std::to_string(i), "x");
    }

    int resets = 0;
    int loaded_count = 0;
    bool saw_entries = false;
    bool reset_after_entries = false;
    f.model.set_change_handler([&](const ModelChange& change) {
        if (change.reset) {
            ++resets;
            if (saw_entries) {
                reset_after_entries = true;
            }
        }
        if (!change.added.empty()) {
            saw_entries = true;
        }
        if (change.loaded) {
            ++loaded_count;
        }
    });

    f.model.open(f.dir.path);
    f.model.open(f.dir.path);
    REQUIRE(run_until(f.loop, [&] { return loaded_count >= 1; }));

    // Drain the probe lane so both added() callbacks have settled.
    bool drained = false;
    static_cast<void>(f.watcher.probe(
        f.dir.path, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));

    // Live updates must still work on the surviving watch.
    f.dir.write("live.txt", "ok");
    REQUIRE(run_until(f.loop, [&] { return find(f.model, "live.txt") != nullptr; }));

    CHECK(resets == 2);
    CHECK_FALSE(reset_after_entries);
    CHECK(loaded_count == 1);
    CHECK(f.model.listing().entries().size() == 65);
}

TEST_CASE("watcher: spared pending descriptors do not leak on replace or cancel") {
    Fixture f;
    const std::filesystem::path base = std::filesystem::canonical(f.dir.path);
    const std::filesystem::path target = base / "target";
    const std::filesystem::path replacement = base / "replacement";
    const std::filesystem::path moved = base / "moved";
    std::filesystem::create_directory(target);
    std::filesystem::create_directory(replacement);

    const std::size_t watches_before = kernel_inotify_watches();

    // First watch cancelled while a second waits on the same path, whose inode is replaced in
    // between: the second watch gets a different wd, and the spared old wd must be freed.
    const auto w1 = f.watcher.watch(target, [](const auto&) {});
    f.watcher.unwatch(w1);
    static_cast<void>(f.watcher.probe(
        target,
        [target, moved, replacement](const nordend::core::CancelToken&) {
            std::filesystem::rename(target, moved);
            std::filesystem::rename(replacement, target);
            return 0;
        },
        [](int) {}));
    bool w2_ready = false;
    const auto w2 = f.watcher.watch(
        target, [](const auto&) {},
        [&](std::error_code error) {
            REQUIRE_FALSE(error);
            w2_ready = true;
        });
    REQUIRE(run_until(f.loop, [&] { return w2_ready; }));
    bool drained = false;
    static_cast<void>(f.watcher.probe(
        target, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));
    CHECK(kernel_inotify_watches() == watches_before + 1);
    f.watcher.unwatch(w2);
    CHECK(kernel_inotify_watches() == watches_before);

    // Second watch is also cancelled after the first watch already parked its wd in spared_.
    auto gate_entered = std::make_shared<std::promise<void>>();
    auto release_gate = std::make_shared<std::promise<void>>();
    const std::shared_future<void> gate = release_gate->get_future().share();

    struct GateGuard {
        std::shared_ptr<std::promise<void>> promise;

        explicit GateGuard(std::shared_ptr<std::promise<void>> p) : promise{std::move(p)} {}

        ~GateGuard() { release(); }

        void release() {
            if (promise) {
                promise->set_value();
                promise.reset();
            }
        }

        GateGuard(const GateGuard&) = delete;
        GateGuard& operator=(const GateGuard&) = delete;
        GateGuard(GateGuard&&) = delete;
        GateGuard& operator=(GateGuard&&) = delete;
    } gate_guard{release_gate};

    const auto w3 = f.watcher.watch(target, [](const auto&) {});
    f.watcher.unwatch(w3);
    static_cast<void>(f.watcher.probe(
        target,
        [gate_entered, gate](const nordend::core::CancelToken&) {
            gate_entered->set_value();
            gate.wait();
            return 0;
        },
        [](int) {}));
    const auto w4 = f.watcher.watch(target, [](const auto&) {});
    gate_entered->get_future().wait();

    // Flush added(w3) on the loop thread while w4 is still blocked behind the gate.
    bool w3_settled = false;
    f.loop.post([&] { w3_settled = true; });
    REQUIRE(run_until(f.loop, [&] { return w3_settled; }));

    f.watcher.unwatch(w4);
    CHECK(kernel_inotify_watches() == watches_before);
    gate_guard.release();
    drained = false;
    static_cast<void>(f.watcher.probe(
        target, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));
    CHECK(kernel_inotify_watches() == watches_before);
}

TEST_CASE("model: replacing a folder before added() re-watches the new inode without leaking") {
    Fixture f;
    const std::filesystem::path base = std::filesystem::canonical(f.dir.path);
    const std::filesystem::path proj = base / "proj";
    const std::filesystem::path proj_old = base / "proj.old";
    std::filesystem::create_directory(proj);
    f.dir.write("proj/old_file.txt", "old");

    const std::size_t watches_before = kernel_inotify_watches();
    std::optional<DirectoryModel> model;
    model.emplace(f.loop, f.pool, f.watcher, nullptr, 10ms);
    int resets = 0;
    model->set_change_handler([&](const ModelChange& change) {
        if (change.reset) {
            ++resets;
        }
    });

    // Replace proj with a brand new directory after inotify_add_watch and before added().
    model->open(proj);
    auto swapped = std::make_shared<std::promise<void>>();
    static_cast<void>(f.watcher.probe(
        proj,
        [proj, proj_old, swapped](const nordend::core::CancelToken&) {
            std::filesystem::rename(proj, proj_old);
            std::filesystem::create_directory(proj);
            std::ofstream{proj / "new_file.txt"} << "new";
            swapped->set_value();
            return 0;
        },
        [](int) {}));
    swapped->get_future().wait();

    REQUIRE(run_until(f.loop, [&] {
        return static_cast<bool>(model->error()) ||
               (resets >= 2 && !model->loading() && find(*model, "new_file.txt") != nullptr &&
                find(*model, "old_file.txt") == nullptr);
    }));
    CHECK_FALSE(model->error());
    CHECK(names(*model) == std::vector<std::string>{"new_file.txt"});

    // Live updates must track the new inode, and the old inode's watch must have been released.
    std::ofstream{proj_old / "ignored_old.txt"} << "old";
    std::ofstream{proj / "live_new.txt"} << "live";
    REQUIRE(run_until(f.loop, [&] { return find(*model, "live_new.txt") != nullptr; }));
    CHECK(names(*model) == std::vector<std::string>{"live_new.txt", "new_file.txt"});

    bool drained = false;
    static_cast<void>(f.watcher.probe(
        proj, [](const nordend::core::CancelToken&) { return true; },
        [&](bool) { drained = true; }));
    REQUIRE(run_until(f.loop, [&] { return drained; }));
    CHECK(kernel_inotify_watches() == watches_before + 1);

    model.reset();
    CHECK(kernel_inotify_watches() == watches_before);
}
