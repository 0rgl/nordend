#include "nordend/fs/directory_model.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <string>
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
