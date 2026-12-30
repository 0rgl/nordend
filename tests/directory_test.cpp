#include "nordend/fs/directory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/sort.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::Entry;
using nordend::fs::EntryKind;
using nordend::fs::Listing;
using nordend::fs::load_directory;
using nordend::fs::read_directory;
using nordend::fs::read_subfolders;
using nordend::fs::ReadOptions;
using nordend::fs::ReadResult;
using nordend::fs::Subfolders;
using nordend::test::TempDir;
using namespace std::chrono_literals;

namespace {

std::vector<Entry> read_all(const std::filesystem::path& path, ReadResult& result,
                            std::vector<std::size_t>* chunk_sizes = nullptr,
                            const ReadOptions& options = {}) {
    std::vector<Entry> entries;
    result = read_directory(path, CancelToken{}, options, [&](std::vector<Entry> chunk) {
        if (chunk_sizes != nullptr) {
            chunk_sizes->push_back(chunk.size());
        }
        std::ranges::move(chunk, std::back_inserter(entries));
    });
    std::ranges::sort(entries, nordend::fs::SortOrder{});
    return entries;
}

const Entry* find(const std::vector<Entry>& entries, std::string_view name) {
    const auto it = std::ranges::find(entries, name, &Entry::name);
    return it == entries.end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE("read_directory: kinds, sizes, links, hidden files") {
    const TempDir dir;
    dir.write("hello.txt", "hello");
    dir.write(".hidden", "");
    std::filesystem::create_directory(dir.path / "sub");
    std::filesystem::create_symlink("hello.txt", dir.path / "link-to-file");
    std::filesystem::create_directory_symlink("sub", dir.path / "link-to-dir");
    std::filesystem::create_symlink("missing", dir.path / "dangling");

    ReadResult result;
    const std::vector<Entry> entries = read_all(dir.path, result);
    CHECK_FALSE(result.error);
    CHECK(result.count == 6);
    REQUIRE(entries.size() == 6);

    const Entry* hello = find(entries, "hello.txt");
    REQUIRE(hello != nullptr);
    CHECK(hello->kind == EntryKind::file);
    CHECK(hello->size == 5);
    CHECK(hello->modified_ns > 0);
    CHECK_FALSE(hello->is_link);
    CHECK(find(entries, ".hidden")->hidden());
    CHECK(find(entries, "sub")->is_directory());

    const Entry* link_dir = find(entries, "link-to-dir");
    CHECK(link_dir->is_directory());
    CHECK(link_dir->is_link);
    CHECK(find(entries, "link-to-file")->kind == EntryKind::file);
    CHECK(find(entries, "link-to-file")->size == 5);
    CHECK(find(entries, "dangling")->kind == EntryKind::other);
    CHECK(find(entries, "dangling")->is_link);
}

TEST_CASE("read_directory: chunks grow from first_chunk to max_chunk") {
    const TempDir dir;
    for (int i = 0; i < 100; ++i) {
        dir.write("f" + std::to_string(i), "");
    }
    ReadResult result;
    std::vector<std::size_t> sizes;
    const auto entries = read_all(dir.path, result, &sizes, {.first_chunk = 4, .max_chunk = 16});
    CHECK(entries.size() == 100);
    CHECK(sizes == std::vector<std::size_t>{4, 8, 16, 16, 16, 16, 16, 8});
}

TEST_CASE("read_directory: errors") {
    const TempDir dir;
    ReadResult result;
    CHECK(read_all(dir.path / "absent", result).empty());
    CHECK(result.error == std::errc::no_such_file_or_directory);
    dir.write("file", "");
    CHECK(read_all(dir.path / "file", result).empty());
    CHECK(result.error == std::errc::not_a_directory);
}

TEST_CASE("read_directory: a cancelled read stops and delivers nothing more") {
    const TempDir dir;
    for (int i = 0; i < 500; ++i) {
        dir.write("f" + std::to_string(i), "");
    }
    const CancelToken token;
    std::size_t delivered = 0;
    read_directory(dir.path, token, {.first_chunk = 10, .max_chunk = 10},
                   [&](const std::vector<Entry>& chunk) {
                       delivered += chunk.size();
                       token.cancel();
                   });
    CHECK(delivered == 10);
}

TEST_CASE("read_subfolders: folders and links to them, in natural order, hidden ones kept") {
    const TempDir dir;
    for (const char* name : {"img10", "img2", "Sub", ".hidden"}) {
        std::filesystem::create_directory(dir.path / name);
    }
    dir.write("file.txt", "");
    std::filesystem::create_directory_symlink("img2", dir.path / "link-to-dir");
    std::filesystem::create_symlink("file.txt", dir.path / "link-to-file");
    std::filesystem::create_symlink("missing", dir.path / "dangling");

    const Subfolders read = read_subfolders(dir.path, CancelToken{}, 100);
    CHECK_FALSE(read.error);
    CHECK(read.names == std::vector<std::string>{".hidden", "img2", "img10", "link-to-dir", "Sub"});
    CHECK(read.more == 0);
}

TEST_CASE("read_subfolders: past the limit, the rest is counted") {
    const TempDir dir;
    for (const char* name : {"e", "d", "c", "b", "a"}) {
        std::filesystem::create_directory(dir.path / name);
    }
    const Subfolders read = read_subfolders(dir.path, CancelToken{}, 3);
    CHECK(read.names == std::vector<std::string>{"a", "b", "c"});
    CHECK(read.more == 2);
}

TEST_CASE("read_subfolders: errors, and the folder it opened") {
    const TempDir dir;
    CHECK(read_subfolders(dir.path / "absent", CancelToken{}, 10).error ==
          std::errc::no_such_file_or_directory);
    dir.write("file", "");
    CHECK(read_subfolders(dir.path / "file", CancelToken{}, 10).error ==
          std::errc::not_a_directory);

    std::filesystem::create_directory(dir.path / "real");
    std::filesystem::create_directory_symlink("real", dir.path / "link");
    struct stat real{};
    REQUIRE(stat((dir.path / "real").c_str(), &real) == 0);
    for (const char* name : {"real", "link"}) {
        const Subfolders read = read_subfolders(dir.path / name, CancelToken{}, 10);
        CHECK_FALSE(read.error);
        CHECK(read.device == real.st_dev);
        CHECK(read.inode == real.st_ino);
    }
}

TEST_CASE("read_subfolders: a cancelled read gives nothing") {
    const TempDir dir;
    for (int i = 0; i < 200; ++i) {
        std::filesystem::create_directory(dir.path / ("d" + std::to_string(i)));
    }
    const CancelToken token;
    token.cancel();
    const Subfolders read = read_subfolders(dir.path, token, 1000);
    CHECK_FALSE(read.error);
    CHECK(read.names.empty());
    CHECK(read.more == 0);
}

namespace {

nordend::fs::StorageKind solid(const std::filesystem::path& /*path*/) {
    return nordend::fs::StorageKind::solid_state;
}

nordend::fs::StorageKind spinning(const std::filesystem::path& /*path*/) {
    return nordend::fs::StorageKind::spinning;
}

struct ManyFiles {
    static constexpr std::size_t kCount = 600;

    ManyFiles() {
        for (std::size_t i = 0; i < kCount; ++i) {
            dir.write(std::format("f{}", i), std::string(i % 7, 'x'));
        }
    }

    TempDir dir;
    EventLoop loop;
    WorkerPool pool{loop, 4};
    std::thread::id caller{std::this_thread::get_id()};
    ReadOptions options{
        .first_chunk = 16, .max_chunk = 32, .pool = &pool, .share_after = 16, .storage = solid};
};

}  // namespace

TEST_CASE("read_directory: several threads deliver every entry once, with its details") {
    ManyFiles f;
    std::mutex mutex;
    std::set<std::thread::id> threads;
    std::map<std::string, std::uint64_t> sizes;
    const ReadResult result =
        read_directory(f.dir.path, CancelToken{}, f.options, [&](const std::vector<Entry>& chunk) {
            std::unique_lock lock{mutex};
            threads.insert(std::this_thread::get_id());
            for (const Entry& entry : chunk) {
                CHECK(sizes.emplace(entry.name, entry.size).second);
                CHECK(entry.kind == EntryKind::file);
                CHECK_FALSE(entry.sort_key.empty());
            }
            const bool alone = threads.size() == 1;
            lock.unlock();
            if (alone) {
                std::this_thread::sleep_for(20ms);  // time for a worker to join
            }
        });
    CHECK_FALSE(result.error);
    CHECK(threads.size() > 1);
    CHECK(result.count == ManyFiles::kCount);
    REQUIRE(sizes.size() == ManyFiles::kCount);
    for (std::size_t i = 0; i < ManyFiles::kCount; ++i) {
        CHECK(sizes.at(std::format("f{}", i)) == i % 7);
    }
}

TEST_CASE("read_directory: links and mount points are left to the calling thread") {
    ManyFiles f;
    f.dir.write("target", "12345");
    for (std::size_t i = 0; i < 200; ++i) {
        std::filesystem::create_symlink("target", f.dir.path / std::format("link{}", i));
    }
    std::filesystem::create_symlink("absent", f.dir.path / "dangling");
    std::filesystem::create_directory(f.dir.path / "share");
    f.options.mount_table = f.dir.path / "target";
    f.dir.write("target", std::format("1 0 0:9 / {} rw - fuse.sshfs host rw\n",
                                      std::filesystem::canonical(f.dir.path / "share").string()));
    const std::uint64_t target_size = std::filesystem::file_size(f.dir.path / "target");
    std::mutex mutex;
    std::set<std::thread::id> threads;
    std::size_t links = 0;
    std::set<std::string> names;
    std::vector<std::string> elsewhere;
    const ReadResult result =
        read_directory(f.dir.path, CancelToken{}, f.options, [&](const std::vector<Entry>& chunk) {
            bool alone = false;
            {
                const std::scoped_lock lock{mutex};
                threads.insert(std::this_thread::get_id());
                alone = threads.size() == 1;
                for (const Entry& entry : chunk) {
                    CHECK(names.insert(entry.name).second);
                    if ((entry.is_link || entry.name == "share") &&
                        std::this_thread::get_id() != f.caller) {
                        elsewhere.push_back(entry.name);
                    }
                    if (entry.name.starts_with("link")) {
                        ++links;
                        CHECK(entry.is_link);
                        CHECK(entry.kind == EntryKind::file);
                        CHECK(entry.size == target_size);
                    }
                    if (entry.name == "dangling") {
                        CHECK(entry.kind == EntryKind::other);
                    }
                }
            }
            if (alone) {
                std::this_thread::sleep_for(20ms);  // time for a worker to join
            }
        });
    CHECK(threads.size() > 1);
    CHECK(elsewhere.empty());
    CHECK(links == 200);
    CHECK(names.contains("share"));
    CHECK(names.size() == ManyFiles::kCount + 203);
    CHECK(result.count == names.size());
}

TEST_CASE("read_directory: a pool with no free worker does not hold it up") {
    ManyFiles f;
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    for (std::size_t i = 0; i < f.pool.thread_count(); ++i) {
        f.pool.assist(nordend::core::Priority::visible, CancelToken{},
                      [released] { released.wait(); });
    }
    std::size_t delivered = 0;
    const ReadResult result =
        read_directory(f.dir.path, CancelToken{}, f.options,
                       [&](const std::vector<Entry>& chunk) { delivered += chunk.size(); });
    release.set_value();
    CHECK(delivered == ManyFiles::kCount);
    CHECK(result.count == ManyFiles::kCount);
}

TEST_CASE("read_directory: one thread on a spinning disk") {
    ManyFiles f;
    f.options.storage = spinning;
    std::size_t elsewhere = 0;
    std::size_t delivered = 0;
    read_directory(f.dir.path, CancelToken{}, f.options, [&](const std::vector<Entry>& chunk) {
        delivered += chunk.size();
        elsewhere += std::this_thread::get_id() == f.caller ? 0U : 1U;
    });
    CHECK(delivered == ManyFiles::kCount);
    CHECK(elsewhere == 0);
}

TEST_CASE("read_directory: nothing is delivered after a cancelled shared read returns") {
    ManyFiles f;
    for (int round = 0; round < 20; ++round) {
        const CancelToken token;
        std::atomic<bool> returned{false};
        std::atomic<std::size_t> late{0};
        std::atomic<std::size_t> delivered{0};
        read_directory(f.dir.path, token, f.options, [&](const std::vector<Entry>& chunk) {
            late += returned ? 1U : 0U;
            delivered += chunk.size();
            if (delivered > 100) {
                token.cancel();
            }
        });
        returned = true;
        CHECK(late == 0);
        CHECK(delivered < ManyFiles::kCount);
    }
}

TEST_CASE("load_directory: chunks on the loop thread, then done, into a sorted Listing") {
    const TempDir dir;
    for (int i = 0; i < 300; ++i) {
        dir.write("IMG_" + std::to_string(i) + ".ORF", "");
    }
    EventLoop loop;
    loop.add_timer(10s, 0ms, [&loop] {
        FAIL_CHECK("event loop watchdog fired");
        loop.quit(-1);
    });
    WorkerPool pool{loop, 2};
    Listing listing;
    int chunks = 0;
    bool done_after_chunks = false;
    load_directory(
        pool, dir.path,
        [&](std::vector<Entry> chunk) {
            ++chunks;
            listing.add(std::move(chunk));
        },
        [&](const ReadResult& result) {
            CHECK_FALSE(result.error);
            CHECK(result.count == 300);
            done_after_chunks = listing.entries().size() == 300;
            loop.quit(0);
        },
        {.first_chunk = 16, .max_chunk = 64});
    CHECK(loop.run() == 0);
    CHECK(done_after_chunks);
    CHECK(chunks >= 1);
    CHECK(chunks <= 6);  // 16 32 64 64 64 60, those that waited together joined
    CHECK(listing.entries().front().name == "IMG_0.ORF");
    CHECK(listing.entries().back().name == "IMG_299.ORF");
}

TEST_CASE("load_directory: sorted chunks stay complete and ordered when stalled or drained live") {
    static constexpr std::size_t kCount = 1200;
    const TempDir dir;
    for (std::size_t i = 0; i < kCount; ++i) {
        dir.write(std::format("item_{}.txt", i), std::string(i % 37, 'x'));
    }

    const auto check_complete = [](const Listing& listing, const nordend::fs::SortOrder& order) {
        REQUIRE(listing.entries().size() == kCount);
        CHECK(std::ranges::is_sorted(listing.entries(), order));
        std::set<std::string> seen;
        for (const Entry& entry : listing.entries()) {
            seen.insert(entry.name);
        }
        CHECK(seen.size() == kCount);
    };

    // Case 1: event loop stays idle for the entire read so all chunks coalesce in Arrived.
    {
        EventLoop loop;
        loop.add_timer(10s, 0ms, [&loop] {
            FAIL_CHECK("event loop watchdog fired");
            loop.quit(-1);
        });
        WorkerPool pool{loop, 4};
        const nordend::fs::SortOrder order{.key = nordend::fs::SortKey::name};
        Listing listing{order};
        int chunks = 0;
        bool saw_empty = false;
        bool all_sorted = true;
        bool done = false;
        bool chunk_after_done = false;

        load_directory(
            pool, dir.path,
            [&](std::vector<Entry> chunk) {
                ++chunks;
                saw_empty = saw_empty || chunk.empty();
                all_sorted = all_sorted && std::ranges::is_sorted(chunk, order);
                chunk_after_done = chunk_after_done || done;
                listing.add(std::move(chunk), &order);
            },
            [&](const ReadResult& result) {
                done = true;
                CHECK_FALSE(result.error);
                CHECK(result.count == kCount);
                loop.quit(0);
            },
            {.first_chunk = 16,
             .max_chunk = 32,
             .share_after = 16,
             .storage = solid,
             .sort_order = order});

        // Hold all worker threads in lower-priority barrier jobs so the higher-priority load has
        // finished before the loop starts taking chunks.
        const std::size_t threads = pool.thread_count();
        auto reached = std::make_shared<std::atomic<std::size_t>>(0);
        auto all_idle = std::make_shared<std::promise<void>>();
        auto release = std::make_shared<std::promise<void>>();
        const std::shared_future<void> released = release->get_future().share();
        for (std::size_t t = 0; t < threads; ++t) {
            static_cast<void>(pool.submit(
                nordend::core::Priority::prefetch,
                [reached, threads, all_idle, released](const CancelToken&) {
                    if (reached->fetch_add(1) + 1 == threads) {
                        all_idle->set_value();
                    }
                    released.wait();
                    return 0;
                },
                [](int) {}));
        }
        all_idle->get_future().wait();
        release->set_value();

        CHECK(loop.run() == 0);
        CHECK(done);
        CHECK(chunks == 1);
        CHECK_FALSE(saw_empty);
        CHECK(all_sorted);
        CHECK_FALSE(chunk_after_done);
        check_complete(listing, order);
    }

    // Case 2: event loop drains chunks concurrently with multi-threaded chunk sorting and merging.
    const std::vector<nordend::fs::SortOrder> orders{
        {.key = nordend::fs::SortKey::name},
        {.key = nordend::fs::SortKey::size, .descending = true},
    };
    for (const nordend::fs::SortOrder& order : orders) {
        for (int round = 0; round < 3; ++round) {
            EventLoop loop;
            loop.add_timer(10s, 0ms, [&loop] {
                FAIL_CHECK("event loop watchdog fired");
                loop.quit(-1);
            });
            WorkerPool pool{loop, 4};
            Listing listing{order};
            bool saw_empty = false;
            bool all_sorted = true;
            bool done = false;
            bool chunk_after_done = false;

            load_directory(
                pool, dir.path,
                [&](std::vector<Entry> chunk) {
                    saw_empty = saw_empty || chunk.empty();
                    all_sorted = all_sorted && std::ranges::is_sorted(chunk, order);
                    chunk_after_done = chunk_after_done || done;
                    listing.add(std::move(chunk), &order);
                },
                [&](const ReadResult& result) {
                    done = true;
                    CHECK_FALSE(result.error);
                    CHECK(result.count == kCount);
                    loop.quit(0);
                },
                {.first_chunk = 8,
                 .max_chunk = 32,
                 .share_after = 8,
                 .storage = solid,
                 .sort_order = order});

            CHECK(loop.run() == 0);
            CHECK(done);
            CHECK_FALSE(saw_empty);
            CHECK(all_sorted);
            CHECK_FALSE(chunk_after_done);
            check_complete(listing, order);
        }
    }
}

TEST_CASE("read_directory: where fstab mounts something and nothing is, nothing there is listed") {
    const TempDir dir;
    const std::filesystem::path share = dir.path / "share";
    std::filesystem::create_directories(share / "Photos");
    dir.write("share/beneath", "");  // on the disk under the mount point
    ReadOptions options;
    options.fstab = dir.write("fstab", "//nas/photos " + share.string() + " cifs nofail 0 0\n");
    ReadResult result;
    for (const std::filesystem::path& folder : {share, share / "Photos"}) {
        CAPTURE(folder);
        CHECK(read_all(folder, result, nullptr, options).empty());
        CHECK(result.error == std::errc::no_such_device);
        CHECK(result.problem ==
              std::format("Nothing is mounted at {}: //nas/photos is not mounted", share.string()));
    }

    // Folders fstab does not name nor have under a mount point, and no fstab, list as ever.
    options.fstab = dir.write("fstab", "//nas/photos /mnt/elsewhere cifs nofail 0 0\n");
    CHECK(read_all(share, result, nullptr, options).size() == 2);
    CHECK_FALSE(result.error);
    CHECK(result.problem.empty());
    options.fstab.clear();
    CHECK(read_all(share, result, nullptr, options).size() == 2);
}
